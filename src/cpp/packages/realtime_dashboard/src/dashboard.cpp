#ifdef __APPLE__
#define GL_SILENCE_DEPRECATION
#endif

#include "realtime_dashboard/dashboard.h"

#include "realtime_dashboard/dashboard_format.h"
#include "realtime_dashboard/dashboard_layout.h"

#include <GLFW/glfw3.h>

#include <algorithm>
#include <cinttypes>
#include <map>
#include <set>
#include <thread>

#include "datetime_utils.h"
#include "imgui.h"
#include "market_data/dataset_manager.h"
#include "imgui_impl_glfw.h"
#include "imgui_impl_opengl3.h"
#include "implot.h"
#include "market_making/backtest_state.h"
#include "market_making/engine.h"
#include "market_data/strategy_state_machine.h"

namespace Charting {

Dashboard& Dashboard::getInstance() {
    static Dashboard instance;
    return instance;
}

Dashboard::~Dashboard() {
    if (is_initialized) {
        shutdown();
    }
}

static inline double lerp(double a, double b, double t) {
    return a + t * (b - a);
}

bool Dashboard::init(int width, int height, const char* title) {
    if (is_initialized) return true;

    // Initialize GLFW
    if (!glfwInit()) return false;

    // macOS specific - Use OpenGL 3.2 Core Profile
    glsl_version = "#version 150";
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 2);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
    glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GL_TRUE);
    glfwWindowHint(GLFW_COCOA_RETINA_FRAMEBUFFER, GLFW_TRUE);

    // Create window with graphics context
    window = glfwCreateWindow(width, height, title, NULL, NULL);
    if (!window) {
        glfwTerminate();
        return false;
    }

    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);  // Enable vsync

    // Setup Dear ImGui context
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImPlot::CreateContext();

    // No imgui.ini. Panel geometry is computed every frame from the viewport,
    // so a persisted copy can only ever be stale -- and it was: a saved layout
    // from an older build kept restoring collapsed, overlapping windows and
    // silently overrode the defaults.
    ImGui::GetIO().IniFilename = nullptr;

    // Configure ImGui style
    ImGui::StyleColorsDark();

    // Setup Platform/Renderer backends
    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init(glsl_version);

    is_initialized = true;
    return true;
}

void Dashboard::add_engine_state_snapshot(
    const Core::EngineStateSnapshot& snapshot) {
    std::lock_guard<std::mutex> lock(data_mutex);

    if (snapshots.empty()) {
        first_snapshot = {std::chrono::system_clock::now(), snapshot};
    }

    last_snapshot = {std::chrono::system_clock::now(), snapshot};
    total_snapshots++;
    last_market_event_time = snapshot.timestamp_ms;

    // Subsample: skip push_back when sim-time delta < SNAPSHOT_MIN_INTERVAL_MS.
    // Without this gate, backtest replay pushes ~25M snapshots per wall-second
    // and the vector reaches 50+ GB by sim-month 11, causing malloc-consolidate
    // CPU starvation that looks like a strategy freeze before the kernel
    // OOM-kills the process.
    const bool should_push =
        snapshots.empty() ||
        (snapshot.timestamp_ms - last_pushed_snapshot_ms) >=
            SNAPSHOT_MIN_INTERVAL_MS;
    if (should_push) {
        snapshots.push_back(snapshot);
        last_pushed_snapshot_ms = snapshot.timestamp_ms;
        // Cap with stride-2 decimation. Halves the working set while
        // preserving snapshots[0] (baseline) and the back (latest).
        if (snapshots.size() > MAX_LIVE_SNAPSHOTS) {
            std::vector<Core::EngineStateSnapshot> kept;
            kept.reserve(snapshots.size() / 2 + 2);
            kept.push_back(std::move(snapshots[0]));
            for (size_t i = 2; i + 1 < snapshots.size(); i += 2) {
                kept.push_back(std::move(snapshots[i]));
            }
            kept.push_back(std::move(snapshots.back()));
            snapshots = std::move(kept);
        }
    }

    if (snapshots.size() >
        1) {  // Need at least 2 snapshots to calculate changes
        const auto& prev =
            snapshots[snapshots.size() - 2];  // Get previous snapshot
        double profit = snapshot.nav.toDouble() - prev.nav.toDouble();

        // Update total profit
        total_profit = snapshot.nav.toDouble() - snapshots[0].nav.toDouble();
        max_profit = std::max(max_profit, total_profit);
    }

    time_t curr_time = snapshot.timestamp_ms / 1000;
    tm curr_tm = *gmtime(&curr_time);

    time_t day_start_time = day_start_tick.timestamp_ms / 1000;
    tm day_start_tm = *gmtime(&day_start_time);

    if (curr_tm.tm_mday != day_start_tm.tm_mday) {
        const double start_nav = day_start_tick.nav.toDouble();
        if (start_nav > 0.0) {
            double day_percentage_change =
                ((snapshot.nav.toDouble() / start_nav) - 1.0) * 100.0;
            if (std::isfinite(day_percentage_change)) {
                day_percentage_changes.push_back(day_percentage_change);
            }
        }
        day_start_tick = snapshot;
    }

    time_t month_start_time = month_start_tick.timestamp_ms / 1000;
    tm month_start_tm = *gmtime(&month_start_time);

    if (curr_tm.tm_mon != month_start_tm.tm_mon) {
        double month_percentage_change =
            ((snapshot.nav.toDouble() / month_start_tick.nav.toDouble()) -
             1.0) *
            100;
        month_percentage_changes.push_back(month_percentage_change);
        month_start_tick = snapshot;
    }

    time_t year_start_time = year_start_tick.timestamp_ms / 1000;
    tm year_start_tm = *gmtime(&year_start_time);

    if (curr_tm.tm_year != year_start_tm.tm_year) {
        double year_percentage_change =
            ((snapshot.nav.toDouble() / year_start_tick.nav.toDouble()) - 1.0) *
            100;
        year_percentage_changes.push_back(year_percentage_change);
        year_start_tick = snapshot;
    }

    // Upsert delta trades into the bounded accumulator keyed by trade id.
    // Earlier this block appended directly into `trades[symbol]` with no
    // trim — that vector grew unbounded for the lifetime of the process
    // (every engine snapshot's new_trades got pushed), reaching 180+ GB
    // RSS on multi-month backtests and OOM-killing the runner. The fix
    // mirrors the pattern poll_backtest_realtime_state() already uses:
    // bounded id-keyed map → rebuild `trades` from active + accumulated.
    for (const auto& [key, new_symbol_trades] : snapshot.new_trades) {
        for (const auto& trade : new_symbol_trades) {
            accumulated_closed_trades_by_id[trade.id] = trade;
        }
    }
    // Active trades belong in the active set, not the closed accumulator.
    for (const auto& trade : snapshot.active_trades) {
        accumulated_closed_trades_by_id.erase(trade.id);
    }
    if (accumulated_closed_trades_by_id.size() > MAX_ACCUMULATED_ITEMS) {
        std::vector<std::pair<long long, unsigned long long>> by_time;
        by_time.reserve(accumulated_closed_trades_by_id.size());
        for (const auto& [id, trade] : accumulated_closed_trades_by_id) {
            by_time.emplace_back(trade.open_time_ms, id);
        }
        std::sort(by_time.begin(), by_time.end());
        const size_t to_remove = accumulated_closed_trades_by_id.size() / 2;
        for (size_t i = 0; i < to_remove; ++i) {
            accumulated_closed_trades_by_id.erase(by_time[i].second);
        }
    }
    trades.clear();
    for (const auto& trade : snapshot.active_trades) {
        trades[trade.symbol].push_back(trade);
    }
    for (const auto& [id, trade] : accumulated_closed_trades_by_id) {
        trades[trade.symbol].push_back(trade);
    }

    if (snapshot.new_orders.size() > 0) {
        for (const auto& [symbol, new_symbol_orders] : snapshot.new_orders) {
            total_orders_seen += new_symbol_orders.size();
            for (const auto& order : new_symbol_orders) {
                if (!order.clob_id.empty() && !order.outcome_name.empty()) {
                    clob_to_outcome_persistent[order.clob_id] = order.outcome_name;
                }
            }
        }
        // Use active orders only (not accumulated history)
        orders.clear();
        for (const auto& order : snapshot.active_orders) {
            orders[order.symbol].push_back(order);
        }
    }

    // Track filled orders
    if (snapshot.new_order_fills.size() > 0) {
        for (const auto& [symbol, new_fills] : snapshot.new_order_fills) {
            for (const auto& fill : new_fills) {
                filled_order_ids.insert(fill.order_id);
            }
        }
    }

    // Overwrite signals for signals panel
    current_signals = snapshot.all_signals;

    // Overwrite active orders for orderbook panel
    current_active_orders = snapshot.active_orders;
    current_active_trades = snapshot.active_trades;
    {
        std::set<std::string> symbols_set;
        for (const auto& order : current_active_orders) {
            symbols_set.insert(order.symbol);
        }
        orderbook_symbols.assign(symbols_set.begin(), symbols_set.end());
        if (orderbook_selected_symbol_idx >=
            static_cast<int>(orderbook_symbols.size())) {
            orderbook_selected_symbol_idx = 0;
        }
    }

    // Track canceled orders
    if (snapshot.new_orders_cancels.size() > 0) {
        for (const auto& [symbol, canceled_orders] :
             snapshot.new_orders_cancels) {
            for (const auto& order : canceled_orders) {
                canceled_order_ids.insert(order.id);
            }
        }
    }

    if (show_buy_and_hold) {
        bool needs_rebalance = false;

        // Check for new symbols and rebalance if needed
        for (const auto& [symbol, current_price] : snapshot.prices) {
            if (prev_prices.find(symbol) == prev_prices.end()) {
                prev_prices[symbol] = current_price;
                needs_rebalance = true;
            }
        }

        // Rebalance to equal weights if new symbols were added
        if (needs_rebalance) {
            double equal_weight = 1.0 / snapshot.prices.size();
            for (const auto& [symbol, _] : snapshot.prices) {
                buy_and_hold_sizes[symbol] = equal_weight;
            }
        }

        // Calculate total buy and hold return for this period
        double period_return = 0.0;
        int valid_symbols = 0;

        for (const auto& [symbol, current_price] : snapshot.prices) {
            auto prev_it = prev_prices.find(symbol);
            if (prev_it != prev_prices.end()) {
                double prev_price = prev_it->second;
                if (current_price <= 0 || prev_price <= 0) continue;

                double symbol_return = (current_price / prev_price) - 1.0;
                period_return += symbol_return * buy_and_hold_sizes[symbol];
                valid_symbols++;

                prev_prices[symbol] = current_price;
            }
        }

        if (buy_and_hold_returns.empty()) {
            buy_and_hold_returns.push_back(1.0);
        } else {
            double last_value = buy_and_hold_returns.back();
            buy_and_hold_returns.push_back(last_value * (1.0 + period_return));
        }
    }

    // Always add new point without resampling
    const long long start_time = snapshots[0].timestamp_ms;
    timestamps.push_back((snapshot.timestamp_ms - start_time) / 1000.0);
    nav_values.push_back(snapshot.nav.toDouble());
    nav_values_with_rebates.push_back((snapshot.nav).toDouble());
    long_exposures.push_back(snapshot.long_exposure.toDouble());
    short_exposures.push_back(snapshot.short_exposure.toDouble());
    margin_notionals.push_back(snapshot.margin_notional.toDouble());
    total_funding_collected += snapshot.funding_collected.toDouble();

    // Update statistics
    max_nav = std::max(max_nav, snapshot.nav.toDouble());
    min_nav = std::min(min_nav, snapshot.nav.toDouble());
    max_exposure = std::max({max_exposure, snapshot.long_exposure.toDouble(),
                             snapshot.short_exposure.toDouble()});
    min_exposure = std::min({min_exposure, snapshot.long_exposure.toDouble(),
                             snapshot.short_exposure.toDouble()});
}

void Dashboard::set_polling_mode(bool enabled, int interval_ms) {
    is_polling_mode = enabled;
    poll_interval_ms = interval_ms;
}

void Dashboard::poll_engine_state() {
    auto now = std::chrono::steady_clock::now();
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        now - last_poll_time);
    if (elapsed.count() < poll_interval_ms) return;
    last_poll_time = now;

    auto snapshot = Core::Engine::getInstance().build_realtime_snapshot();
    auto new_trades_from_engine = Core::Engine::getInstance().get_new_trades();
    auto new_fills_from_engine =
        Core::Engine::getInstance().get_new_order_fills();

    std::lock_guard<std::mutex> lock(data_mutex);

    if (snapshots.empty()) {
        first_snapshot = {std::chrono::system_clock::now(), snapshot};
        day_start_tick = snapshot;
        month_start_tick = snapshot;
        year_start_tick = snapshot;
    }

    last_snapshot = {std::chrono::system_clock::now(), snapshot};
    total_snapshots++;
    last_market_event_time = snapshot.timestamp_ms;

    // See add_engine_state_snapshot for the rationale on subsampling +
    // decimation. Polling mode is normally throttled by poll_interval_ms but
    // we apply the same cap here defensively so neither code path can leak.
    const bool should_push =
        snapshots.empty() ||
        (snapshot.timestamp_ms - last_pushed_snapshot_ms) >=
            SNAPSHOT_MIN_INTERVAL_MS;
    if (should_push) {
        snapshots.push_back(snapshot);
        last_pushed_snapshot_ms = snapshot.timestamp_ms;
        if (snapshots.size() > MAX_LIVE_SNAPSHOTS) {
            std::vector<Core::EngineStateSnapshot> kept;
            kept.reserve(snapshots.size() / 2 + 2);
            kept.push_back(std::move(snapshots[0]));
            for (size_t i = 2; i + 1 < snapshots.size(); i += 2) {
                kept.push_back(std::move(snapshots[i]));
            }
            kept.push_back(std::move(snapshots.back()));
            snapshots = std::move(kept);
        }
    }

    if (snapshots.size() > 1) {
        total_profit = snapshot.nav.toDouble() - snapshots[0].nav.toDouble();
        max_profit = std::max(max_profit, total_profit);
    }

    // Overwrite quote assets and inventories
    current_quote_assets = snapshot.quote_assets;
    current_inventories = snapshot.inventories;

    // Overwrite signals
    current_signals = snapshot.all_signals;

    current_telemetry_ =
        Core::Engine::getInstance().get_latest_strategy_telemetry();
    current_active_trades = snapshot.active_trades;

    // Overwrite active orders and rebuild symbol list
    current_active_orders = snapshot.active_orders;
    {
        std::set<std::string> symbols_set;
        for (const auto& order : current_active_orders) {
            symbols_set.insert(order.symbol);
        }
        orderbook_symbols.assign(symbols_set.begin(), symbols_set.end());
        if (orderbook_selected_symbol_idx >=
            static_cast<int>(orderbook_symbols.size())) {
            orderbook_selected_symbol_idx = 0;
        }
    }

    // Grow persistent outcome map from active orders
    for (const auto& order : snapshot.active_orders) {
        if (!order.clob_id.empty() && !order.outcome_name.empty()) {
            clob_to_outcome_persistent[order.clob_id] = order.outcome_name;
        }
    }

    // Accumulate fill volume (deduplicated by fill ID)
    for (const auto& [key, fills] : new_fills_from_engine) {
        for (const auto& fill : fills) {
            if (fill.trade_creation_type == Core::TradeCreationType::MINT)
                continue;
            if (seen_fill_ids.insert(fill.order_fill_id).second) {
                total_fill_volume_usd +=
                    fill.price.toDouble() * fill.fill_amount.toDouble();
            }
        }
    }

    // Accumulate closed trades from engine's new_trades buffer.
    // get_new_trades() returns all trades (with final state) since last flush.
    // We upsert by trade ID so closed trades get their final fills/prices.
    {
        for (const auto& [symbol, new_symbol_trades] : new_trades_from_engine) {
            for (const auto& trade : new_symbol_trades) {
                accumulated_closed_trades_by_id[trade.id] = trade;
            }
        }
    }

    // Also detect trades that left active set but weren't in new_trades
    // (fallback — use last known active state)
    {
        std::unordered_set<unsigned long long> current_active_ids;
        for (const auto& trade : snapshot.active_trades) {
            current_active_ids.insert(trade.id);
        }
        for (const auto& prev_id : prev_active_trade_ids) {
            if (current_active_ids.find(prev_id) == current_active_ids.end()) {
                // Only add if not already captured via new_trades
                if (accumulated_closed_trades_by_id.find(prev_id) ==
                    accumulated_closed_trades_by_id.end()) {
                    // We don't have the final state — skip, it will appear
                    // in new_trades on the next poll
                }
            }
        }
        prev_active_trade_ids = std::move(current_active_ids);
    }

    // Remove active trades from accumulated (they belong in active set)
    for (const auto& trade : snapshot.active_trades) {
        accumulated_closed_trades_by_id.erase(trade.id);
    }

    // Cap accumulation
    if (accumulated_closed_trades_by_id.size() > MAX_ACCUMULATED_ITEMS) {
        // Find oldest trades by open_time_ms and erase them
        std::vector<std::pair<long long, unsigned long long>> by_time;
        by_time.reserve(accumulated_closed_trades_by_id.size());
        for (const auto& [id, trade] : accumulated_closed_trades_by_id) {
            by_time.emplace_back(trade.open_time_ms, id);
        }
        std::sort(by_time.begin(), by_time.end());
        size_t to_remove = accumulated_closed_trades_by_id.size() / 2;
        for (size_t i = 0; i < to_remove; i++) {
            accumulated_closed_trades_by_id.erase(by_time[i].second);
        }
    }

    // Populate trades: active + accumulated closed, grouped by symbol
    trades.clear();
    for (const auto& trade : snapshot.active_trades) {
        trades[trade.symbol].push_back(trade);
    }
    for (const auto& [id, trade] : accumulated_closed_trades_by_id) {
        trades[trade.symbol].push_back(trade);
    }

    // Overwrite orders from active orders (grouped by symbol)
    orders.clear();
    for (const auto& order : snapshot.active_orders) {
        orders[order.symbol].push_back(order);
    }

    // Buy and hold tracking
    if (show_buy_and_hold) {
        bool needs_rebalance = false;
        for (const auto& [symbol, current_price] : snapshot.prices) {
            if (prev_prices.find(symbol) == prev_prices.end()) {
                prev_prices[symbol] = current_price;
                needs_rebalance = true;
            }
        }
        if (needs_rebalance) {
            double equal_weight = 1.0 / snapshot.prices.size();
            for (const auto& [symbol, _] : snapshot.prices) {
                buy_and_hold_sizes[symbol] = equal_weight;
            }
        }
        double period_return = 0.0;
        for (const auto& [symbol, current_price] : snapshot.prices) {
            auto prev_it = prev_prices.find(symbol);
            if (prev_it != prev_prices.end()) {
                double prev_price = prev_it->second;
                if (current_price > 0 && prev_price > 0) {
                    double symbol_return = (current_price / prev_price) - 1.0;
                    period_return += symbol_return * buy_and_hold_sizes[symbol];
                }
                prev_prices[symbol] = current_price;
            }
        }
        if (buy_and_hold_returns.empty()) {
            buy_and_hold_returns.push_back(1.0);
        } else {
            double last_value = buy_and_hold_returns.back();
            buy_and_hold_returns.push_back(last_value * (1.0 + period_return));
        }
    }

    // Append new data point for equity curve
    const long long start_time = snapshots[0].timestamp_ms;
    timestamps.push_back((snapshot.timestamp_ms - start_time) / 1000.0);
    nav_values.push_back(snapshot.nav.toDouble());
    nav_values_with_rebates.push_back(snapshot.nav.toDouble());
    long_exposures.push_back(snapshot.long_exposure.toDouble());
    short_exposures.push_back(snapshot.short_exposure.toDouble());
    margin_notionals.push_back(snapshot.margin_notional.toDouble());
    total_funding_collected += snapshot.funding_collected.toDouble();

    // Update statistics
    max_nav = std::max(max_nav, snapshot.nav.toDouble());
    min_nav = std::min(min_nav, snapshot.nav.toDouble());
    max_exposure = std::max({max_exposure, snapshot.long_exposure.toDouble(),
                             snapshot.short_exposure.toDouble()});
    min_exposure = std::min({min_exposure, snapshot.long_exposure.toDouble(),
                             snapshot.short_exposure.toDouble()});
}

void Dashboard::poll_backtest_realtime_state() {
    auto now = std::chrono::steady_clock::now();
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        now - last_backtest_realtime_poll_time);
    if (elapsed.count() < backtest_realtime_poll_interval_ms) return;
    last_backtest_realtime_poll_time = now;

    auto snapshot = Core::Engine::getInstance().build_realtime_snapshot();

    std::lock_guard<std::mutex> lock(data_mutex);

    // Overwrite current-state fields only (not time-series data)
    current_quote_assets = snapshot.quote_assets;
    current_inventories = snapshot.inventories;
    current_signals = snapshot.all_signals;

    current_active_orders = snapshot.active_orders;
    current_active_trades = snapshot.active_trades;
    {
        std::set<std::string> symbols_set;
        for (const auto& order : current_active_orders) {
            symbols_set.insert(order.symbol);
        }
        orderbook_symbols.assign(symbols_set.begin(), symbols_set.end());
        if (orderbook_selected_symbol_idx >=
            static_cast<int>(orderbook_symbols.size())) {
            orderbook_selected_symbol_idx = 0;
        }
    }
}

void Dashboard::update_visualization_data() {
    TimeUtils::ExecutionTimeMsInScope execution_time_ms(
        "update_visualization_data");

    std::lock_guard<std::mutex> lock(data_mutex);

    if (snapshots.empty()) return;

    // Reset only visualization-related statistics
    max_nav = min_nav = snapshots[0].nav.toDouble();
    max_exposure = min_exposure =
        std::max(snapshots[0].long_exposure.toDouble(),
                 snapshots[0].short_exposure.toDouble());

    // Clear previous data
    timestamps.clear();
    nav_values.clear();
    nav_values_with_rebates.clear();
    long_exposures.clear();
    short_exposures.clear();
    margin_notionals.clear();

    // Reserve space
    timestamps.reserve(VISUALIZATION_POINTS);
    nav_values.reserve(VISUALIZATION_POINTS);
    nav_values_with_rebates.reserve(VISUALIZATION_POINTS);
    long_exposures.reserve(VISUALIZATION_POINTS);
    short_exposures.reserve(VISUALIZATION_POINTS);
    margin_notionals.reserve(VISUALIZATION_POINTS);

    // Calculate sampling interval
    const size_t num_samples = snapshots.size();
    const double sample_step =
        static_cast<double>(num_samples - 1) / (VISUALIZATION_POINTS - 1);
    const long long start_time = snapshots[0].timestamp_ms;

    // Resample data at equal intervals
    for (size_t i = 0; i < VISUALIZATION_POINTS; ++i) {
        double pos = i * sample_step;
        size_t idx = static_cast<size_t>(pos);
        double frac = pos - idx;

        // Handle the last point
        if (i == VISUALIZATION_POINTS - 1) {
            idx = snapshots.size() - 1;
            frac = 0;
        }

        const auto& snapshot = snapshots[idx];
        const auto& next_snapshot =
            (idx + 1 < snapshots.size()) ? snapshots[idx + 1] : snapshots[idx];

        // Linear interpolation between points
        double nav =
            lerp(snapshot.nav.toDouble(), next_snapshot.nav.toDouble(), frac);
        double long_exp = lerp(snapshot.long_exposure.toDouble(),
                               next_snapshot.long_exposure.toDouble(), frac);
        double short_exp = lerp(snapshot.short_exposure.toDouble(),
                                next_snapshot.short_exposure.toDouble(), frac);
        double margin = lerp(snapshot.margin_notional.toDouble(),
                             next_snapshot.margin_notional.toDouble(), frac);
        double time = lerp(snapshot.timestamp_ms - start_time,
                           next_snapshot.timestamp_ms - start_time, frac) /
                      1000.0;

        // Update statistics
        max_nav = std::max(max_nav, nav);
        min_nav = std::min(min_nav, nav);
        max_exposure = std::max({max_exposure, long_exp, short_exp});
        min_exposure = std::min({min_exposure, long_exp, short_exp});

        // Interpolate rebated NAV
        double nav_rebated = lerp((snapshot.nav).toDouble(),
                                  (next_snapshot.nav).toDouble(), frac);

        // Store resampled data
        timestamps.push_back(time);
        nav_values.push_back(nav);
        nav_values_with_rebates.push_back(nav_rebated);
        long_exposures.push_back(long_exp);
        short_exposures.push_back(short_exp);
        margin_notionals.push_back(margin);
    }
}

void Dashboard::poll_dataset_summaries() {
    auto now = std::chrono::steady_clock::now();
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        now - last_dataset_poll_time);
    if (elapsed.count() < DATASET_POLL_INTERVAL_MS) return;
    last_dataset_poll_time = now;

    auto summaries =
        MarketData::DatasetsManager::get_instance().build_dataset_summaries();
    const auto init_done = static_cast<size_t>(
        std::count_if(summaries.begin(), summaries.end(),
                      [](const MarketData::DatasetSummary& summary) {
                          return summary.init_fetch_done;
                      }));

    std::lock_guard<std::mutex> lock(data_mutex);
    dataset_summaries = std::move(summaries);
    dataset_init_done_count_ = init_done;
}

bool Dashboard::update() {
    if (!is_initialized || glfwWindowShouldClose(window)) return false;

    // Started here rather than in init() so it sees set_polling_mode().
    if (!poller_running_.exchange(true)) {
        poller_thread_ = std::thread([this]() { poller_loop(); });
    }

    glfwPollEvents();

    // Start the Dear ImGui frame
    ImGui_ImplOpenGL3_NewFrame();
    ImGui_ImplGlfw_NewFrame();
    ImGui::NewFrame();

    // Render our frame
    render_frame();

    // Rendering
    ImGui::Render();
    int display_w, display_h;
    glfwGetFramebufferSize(window, &display_w, &display_h);
    glViewport(0, 0, display_w, display_h);
    glClearColor(0.1f, 0.1f, 0.1f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    glfwSwapBuffers(window);

    return true;
}

void Dashboard::poller_loop() {
    while (poller_running_.load()) {
        if (is_polling_mode) {
            poll_engine_state();
        }
        bool backtest_view = false;
        {
            std::lock_guard<std::mutex> lock(data_mutex);
            backtest_view = backtest_realtime_view;
        }
        if (backtest_view && !is_polling_mode) {
            poll_backtest_realtime_state();
        }
        poll_dataset_summaries();
        poll_health();
        poll_strategy_summaries();
        std::this_thread::sleep_for(std::chrono::milliseconds(POLLER_TICK_MS));
    }
}

void Dashboard::shutdown() {
    if (!is_initialized) return;

    poller_running_.store(false);
    if (poller_thread_.joinable()) poller_thread_.join();

    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImPlot::DestroyContext();
    ImGui::DestroyContext();
    glfwDestroyWindow(window);
    glfwTerminate();

    window = nullptr;
    is_initialized = false;
}

void Dashboard::set_live_trades(
    const std::vector<Core::Trade>& trades_from_db) {
    std::lock_guard<std::mutex> lock(data_mutex);
    live_trades.clear();
    for (const auto& trade : trades_from_db) {
        live_trades[trade.symbol].push_back(trade);
    }
}

void Dashboard::set_event_start_times(
    const std::unordered_map<std::string, long long>& times) {
    std::lock_guard<std::mutex> lock(data_mutex);
    symbol_event_start_times = times;
}

void Dashboard::set_private_stream_status_provider(
    std::function<std::vector<MarketData::StreamStatus>()> provider) {
    std::lock_guard<std::mutex> lock(provider_mutex_);
    private_stream_status_provider_ = std::move(provider);
}

void Dashboard::set_observability_batch(
    const Core::ObservabilityBatch& batch) {
    std::shared_ptr<const Core::EngineHealthSnapshot> engine_health;
    if (batch.engine.has_value()) {
        engine_health =
            std::make_shared<const Core::EngineHealthSnapshot>(*batch.engine);
    }
    std::shared_ptr<const std::vector<Core::StrategyHealthSnapshot>>
        strategy_health;
    if (!batch.strategies.empty()) {
        strategy_health =
            std::make_shared<const std::vector<Core::StrategyHealthSnapshot>>(
                batch.strategies);
    }
    const long long now_ms = DatetimeUtils::get_current_time_ms();

    std::lock_guard<std::mutex> lock(data_mutex);
    if (engine_health) {
        if (engine_health_ && now_ms > engine_health_at_ms_) {
            engine_events_per_sec_ =
                static_cast<double>(engine_health->total_market_events -
                                    engine_health_->total_market_events) *
                1000.0 / static_cast<double>(now_ms - engine_health_at_ms_);
        }
        engine_health_ = std::move(engine_health);
        engine_health_at_ms_ = now_ms;
    }
    if (strategy_health) {
        strategy_health_ = std::move(strategy_health);
        strategy_health_at_ms_ = now_ms;
    }
}

StateMachineStatus Dashboard::to_state_machine_status(
    const MarketData::StrategyStateMachine& sm) {
    const auto [synced, total] = sm.get_sync_progress();
    return StateMachineStatus{
        .name = sm.get_name(),
        .has_loaded_state = sm.has_loaded_state(),
        .is_live_mode = sm.is_live_mode(),
        .is_fully_synced = sm.is_fully_synced(),
        .synced_deps = synced,
        .total_deps = total,
        .latest_event_ts_ms = sm.get_latest_event_ts_ms(),
    };
}

void Dashboard::render_controls_pane() {
    begin_pane(PanelSlot::Controls);
    ImGui::Checkbox("Render Chart", &render_chart);

    if (is_polling_mode) {

        ImGui::TextColored(ImVec4(0.2f, 0.9f, 0.2f, 1.0f), "LIVE");
        ImGui::SameLine();
        ImGui::Text("Polling every %d ms", poll_interval_ms);

    } else {
        // Simulation controls (backtest mode)

        {
            bool paused = Core::BacktestState::getInstance().is_paused.load(
                std::memory_order_relaxed);
            if (paused) {
                ImGui::PushStyleColor(ImGuiCol_Button,
                                      ImVec4(0.2f, 0.7f, 0.2f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered,
                                      ImVec4(0.3f, 0.8f, 0.3f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive,
                                      ImVec4(0.1f, 0.6f, 0.1f, 1.0f));
            } else {
                ImGui::PushStyleColor(ImGuiCol_Button,
                                      ImVec4(0.8f, 0.7f, 0.0f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered,
                                      ImVec4(0.9f, 0.8f, 0.1f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive,
                                      ImVec4(0.7f, 0.6f, 0.0f, 1.0f));
            }
            if (ImGui::Button(paused ? "Resume" : "Pause", ImVec2(200, 40))) {
                Core::BacktestState::getInstance().toggle_pause();
            }
            ImGui::PopStyleColor(3);
        }

        if (ImGui::Button("Stop Simulation", ImVec2(200, 40))) {
            ::Core::Engine::getInstance().gracefully_stop();

            Core::BacktestState::getInstance().stop();

            std::thread([]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                std::_Exit(0);
            }).detach();
        }

        ImGui::Separator();
        ImGui::Checkbox("Real-time Engine State", &backtest_realtime_view);

    }
    end_pane();
}

void Dashboard::render_frame() {
    // One lock for the whole frame. Each panel used to take its own, so panels
    // within a single frame could render from different engine states -- a
    // position could show open in one and closed in the next. The poller runs
    // once a second and a frame is ~16ms, so holding it across the frame costs
    // nothing measurable and buys a consistent view.
    std::lock_guard<std::mutex> lock(data_mutex);
    if (timestamps.empty()) return;

    // One fullscreen host window carrying the tab bar. Panels are child panes
    // inside it, so nothing floats, overlaps or collapses.
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::Begin("##dashboard_host", nullptr,
                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                     ImGuiWindowFlags_NoBringToFrontOnFocus |
                     ImGuiWindowFlags_NoScrollbar);

    if (ImGui::BeginTabBar("##dashboard_tabs")) {
        if (ImGui::BeginTabItem("Overview")) {
            begin_tab_content();
            render_controls_pane();
            render_statistics();
            if (render_chart) {
                render_equity_curve();
                render_period_returns();
            }
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Positions")) {
            begin_tab_content();
            render_inventories_panel();
            render_orders_panel();
            render_active_orderbook_panel();
            render_trades_panel();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Strategies")) {
            begin_tab_content();
            render_strategy_list_panel();
            render_strategy_detail_panel();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Signals")) {
            begin_tab_content();
            render_signals_panel();
            ImGui::EndTabItem();
        }
        // Backtests have no websockets. "###" pins the tab id so the problem
        // count can change without resetting the selected tab.
        if (is_polling_mode) {
            const int problems = count_stream_problems();
            const std::string label =
                problems > 0 ? "Health (" + std::to_string(problems) +
                                   "!)###health_tab"
                             : std::string("Health###health_tab");
            if (problems > 0) {
                ImGui::PushStyleColor(ImGuiCol_Text, Palette::bad);
            }
            const bool open = ImGui::BeginTabItem(label.c_str());
            if (problems > 0) ImGui::PopStyleColor();
            if (open) {
                begin_tab_content();
                render_health_summary_panel();
                render_streams_panel();
                render_state_machines_panel();
                ImGui::EndTabItem();
            }
        }
        if (ImGui::BeginTabItem("Data")) {
            begin_tab_content();
            render_datasets_panel();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    ImGui::End();
}

}  // namespace Charting