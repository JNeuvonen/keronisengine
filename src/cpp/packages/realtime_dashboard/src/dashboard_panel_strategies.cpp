#include "realtime_dashboard/dashboard.h"

#include "realtime_dashboard/dashboard_format.h"
#include "realtime_dashboard/dashboard_layout.h"

#include <algorithm>
#include <unordered_map>

#include "datetime_utils.h"
#include "imgui.h"
#include "market_making/engine.h"
#include "market_making/strategy.h"
#include "market_making/ticker.h"

namespace Charting {
namespace {

bool all_state_machines_synced(const StrategySummary& s) {
    return std::all_of(
        s.state_machines.begin(), s.state_machines.end(),
        [](const StateMachineStatus& m) { return m.is_fully_synced; });
}

ImVec4 strategy_color(const StrategySummary& s) {
    if (s.is_disabled) return Palette::muted;
    if (s.is_paused || s.is_in_reduce_only || !all_state_machines_synced(s)) {
        return Palette::warn;
    }
    return Palette::ok;
}

const Core::StrategyHealthSnapshot* find_health(
    const std::shared_ptr<const std::vector<Core::StrategyHealthSnapshot>>&
        health,
    int strategy_id) {
    if (!health) return nullptr;
    for (const auto& h : *health) {
        if (h.strategy_id == strategy_id) return &h;
    }
    return nullptr;
}

void pnl_text(double pnl) {
    ImGui::TextColored(pnl >= 0 ? Palette::ok : Palette::bad, "%.2f", pnl);
}

}  // namespace

void Dashboard::poll_strategy_summaries() {
    const auto now = std::chrono::steady_clock::now();
    if (now - last_strategy_poll_time_ <
        std::chrono::milliseconds(STATUS_POLL_INTERVAL_MS)) {
        return;
    }
    last_strategy_poll_time_ = now;

    auto& engine = Core::Engine::getInstance();
    const bool is_ready = engine.get_is_state_ready();
    std::vector<StrategySummary> summaries;
    if (is_ready) {
        for (const auto& strategy : engine.get_strategies()) {
            const auto& db = strategy->strategy_config;
            StrategySummary s;
            s.id = db.id;
            s.name = db.strategy_name;
            s.type = db.strategy_type;
            s.account_mode = strategy->account_mode;
            s.is_disabled = db.is_disabled;
            s.is_paused = strategy->stop_making_markets.load();
            s.is_in_reduce_only = strategy->is_in_reduce_only;
            s.is_using_hedges = strategy->is_using_hedges;
            s.is_market_making = strategy->is_market_making_strategy;
            s.needs_to_run_realtime = strategy->needs_to_run_realtime;
            s.virtual_balance = strategy->get_virtual_balance();
            {
                auto lock = strategy->lock_on_pred_market_strat();
                for (const auto& [symbol, ticker] : strategy->trade_tickers) {
                    s.trade_ticker_symbols.push_back(symbol);
                    s.open_trade_count += ticker->active_trade_count.load(
                        std::memory_order_relaxed);
                }
            }
            std::sort(s.trade_ticker_symbols.begin(),
                      s.trade_ticker_symbols.end());
            if (strategy->strategy_event_state_machine) {
                s.state_machines.push_back(to_state_machine_status(
                    *strategy->strategy_event_state_machine));
            }
            for (const auto& watched : strategy->watched_state_machines) {
                if (watched.sm) {
                    s.state_machines.push_back(
                        to_state_machine_status(*watched.sm));
                }
            }
            summaries.push_back(std::move(s));
        }
        std::sort(summaries.begin(), summaries.end(),
                  [](const StrategySummary& a, const StrategySummary& b) {
                      if (a.is_disabled != b.is_disabled) return b.is_disabled;
                      return a.id < b.id;
                  });
    }

    std::lock_guard<std::mutex> lock(data_mutex);
    engine_state_ready_ = is_ready;
    strategy_summaries_ = std::move(summaries);
    realized_pnl_by_strategy_.clear();
    for (const auto& [id, trade] : accumulated_closed_trades_by_id) {
        realized_pnl_by_strategy_[trade.strategy_id] += trade.pnl.toDouble();
    }
    const bool selection_exists = std::any_of(
        strategy_summaries_.begin(), strategy_summaries_.end(),
        [&](const StrategySummary& s) { return s.id == selected_strategy_id_; });
    if (!selection_exists && !strategy_summaries_.empty()) {
        selected_strategy_id_ = strategy_summaries_.front().id;
    }
}

void Dashboard::render_strategy_list_panel() {
    begin_pane(PanelSlot::StrategyList);

    ImGui::Checkbox("Show disabled", &show_disabled_strategies_);

    if (strategy_summaries_.empty()) {
        ImGui::TextDisabled(engine_state_ready_ ? "No strategies loaded"
                                                : "Waiting for engine state");
        end_pane();
        return;
    }

    std::unordered_map<int, int> active_orders;
    for (const auto& order : current_active_orders) {
        active_orders[order.strategy_id]++;
    }

    if (ImGui::BeginTable("strategy_list", 7,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_ScrollY |
                              ImGuiTableFlags_Resizable)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("##state", ImGuiTableColumnFlags_WidthFixed,
                                ImGui::GetTextLineHeight());
        ImGui::TableSetupColumn("ID");
        ImGui::TableSetupColumn("Name");
        ImGui::TableSetupColumn("Type");
        ImGui::TableSetupColumn("Open");
        ImGui::TableSetupColumn("Orders");
        ImGui::TableSetupColumn("Realized (session)");
        ImGui::TableHeadersRow();

        for (const auto& s : strategy_summaries_) {
            if (s.is_disabled && !show_disabled_strategies_) continue;
            ImGui::TableNextRow();
            ImGui::PushID(s.id);
            if (s.is_disabled) {
                ImGui::PushStyleColor(ImGuiCol_Text, Palette::muted);
            }

            ImGui::TableSetColumnIndex(0);
            status_dot(strategy_color(s));

            ImGui::TableSetColumnIndex(1);
            const std::string id_label = std::to_string(s.id);
            if (ImGui::Selectable(id_label.c_str(),
                                  selected_strategy_id_ == s.id,
                                  ImGuiSelectableFlags_SpanAllColumns)) {
                selected_strategy_id_ = s.id;
            }

            ImGui::TableSetColumnIndex(2);
            ImGui::TextUnformatted(s.name.c_str());
            ImGui::TableSetColumnIndex(3);
            ImGui::TextUnformatted(s.type.c_str());
            ImGui::TableSetColumnIndex(4);
            ImGui::Text("%d", s.open_trade_count);
            ImGui::TableSetColumnIndex(5);
            const auto orders_it = active_orders.find(s.id);
            ImGui::Text("%d",
                        orders_it == active_orders.end() ? 0 : orders_it->second);
            ImGui::TableSetColumnIndex(6);
            const auto pnl_it = realized_pnl_by_strategy_.find(s.id);
            pnl_text(pnl_it == realized_pnl_by_strategy_.end() ? 0.0
                                                               : pnl_it->second);

            if (s.is_disabled) ImGui::PopStyleColor();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }

    end_pane();
}

void Dashboard::render_strategy_detail_panel() {
    begin_pane(PanelSlot::StrategyDetail);

    const auto it = std::find_if(
        strategy_summaries_.begin(), strategy_summaries_.end(),
        [&](const StrategySummary& s) { return s.id == selected_strategy_id_; });
    if (it == strategy_summaries_.end()) {
        ImGui::TextDisabled("Select a strategy");
        end_pane();
        return;
    }
    const StrategySummary& s = *it;
    const long long now_ms = DatetimeUtils::get_current_time_ms();

    status_dot(strategy_color(s));
    ImGui::SameLine();
    ImGui::Text("%s   id %d   %s", s.name.c_str(), s.id, s.type.c_str());

    auto tag = [](const char* text, const ImVec4& color) {
        ImGui::SameLine();
        ImGui::TextColored(color, "[%s]", text);
    };
    ImGui::TextDisabled("account: %s", s.account_mode.c_str());
    if (s.is_disabled) tag("DISABLED", Palette::muted);
    if (s.is_paused) tag("PAUSED", Palette::warn);
    if (s.is_in_reduce_only) tag("REDUCE-ONLY", Palette::warn);
    if (s.is_market_making) tag("MM", Palette::idle);
    if (s.is_using_hedges) tag("HEDGES", Palette::idle);
    if (s.needs_to_run_realtime) tag("REALTIME", Palette::idle);

    std::vector<const Core::Trade*> open_trades;
    for (const auto& trade : current_active_trades) {
        if (trade.strategy_id == s.id) open_trades.push_back(&trade);
    }
    std::vector<const Core::Order*> orders;
    for (const auto& order : current_active_orders) {
        if (order.strategy_id == s.id) orders.push_back(&order);
    }
    std::vector<const Core::Signal*> signals;
    for (const auto& sig : current_signals) {
        if (sig.strategy_id == s.id) signals.push_back(&sig);
    }
    const auto realized_it = realized_pnl_by_strategy_.find(s.id);
    const double realized =
        realized_it == realized_pnl_by_strategy_.end() ? 0.0
                                                       : realized_it->second;

    ImGui::Text("Virtual balance %.2f   Open trades %d   Active orders %zu",
                s.virtual_balance, s.open_trade_count, orders.size());
    ImGui::SameLine();
    ImGui::Text("  Realized (session)");
    ImGui::SameLine();
    pnl_text(realized);

    if (const auto* health = find_health(strategy_health_, s.id)) {
        ImGui::Text(
            "Last window: %llu decisions, %llu placed, %llu cancelled",
            health->period_counts.value("decisions", 0ULL),
            health->period_counts.value("orders_placed", 0ULL),
            health->period_counts.value("orders_cancelled", 0ULL));
        ImGui::SameLine();
        ImGui::TextDisabled(
            "(%s ago)",
            Format::age_ms(now_ms - strategy_health_at_ms_).c_str());
    }
    ImGui::Separator();

    if (ImGui::BeginChild("##strategy_detail_scroll")) {
        const std::string sm_header =
            "State machines (" + std::to_string(s.state_machines.size()) +
            ")###sm";
        if (!s.state_machines.empty() &&
            ImGui::CollapsingHeader(sm_header.c_str(),
                                    ImGuiTreeNodeFlags_DefaultOpen) &&
            ImGui::BeginTable("strategy_sms", 4,
                              ImGuiTableFlags_Borders |
                                  ImGuiTableFlags_RowBg)) {
            ImGui::TableSetupColumn("Name");
            ImGui::TableSetupColumn("Mode");
            ImGui::TableSetupColumn("Deps synced");
            ImGui::TableSetupColumn("Latest event");
            ImGui::TableHeadersRow();
            for (const auto& m : s.state_machines) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextUnformatted(m.name.c_str());
                ImGui::TableSetColumnIndex(1);
                const bool ok = m.has_loaded_state && m.is_fully_synced;
                ImGui::TextColored(ok ? Palette::ok : Palette::warn, "%s",
                                   !m.has_loaded_state ? "not loaded"
                                   : m.is_live_mode    ? "live"
                                                       : "syncing");
                ImGui::TableSetColumnIndex(2);
                ImGui::Text("%d / %d", m.synced_deps, m.total_deps);
                ImGui::TableSetColumnIndex(3);
                if (m.latest_event_ts_ms > 0) {
                    ImGui::TextUnformatted(
                        Format::age_ms(now_ms - m.latest_event_ts_ms).c_str());
                } else {
                    ImGui::TextDisabled("-");
                }
            }
            ImGui::EndTable();
        }

        const std::string tickers_header =
            "Trade tickers (" + std::to_string(s.trade_ticker_symbols.size()) +
            ")###tickers";
        if (ImGui::CollapsingHeader(tickers_header.c_str())) {
            std::string joined;
            for (const auto& symbol : s.trade_ticker_symbols) {
                if (!joined.empty()) joined += ", ";
                joined += symbol;
            }
            ImGui::TextWrapped("%s", joined.c_str());
        }

        if (ImGui::CollapsingHeader("Telemetry###telemetry",
                                    ImGuiTreeNodeFlags_DefaultOpen)) {
            const Core::StrategyTelemetryEvent* telemetry = nullptr;
            if (current_telemetry_) {
                const auto tel_it = current_telemetry_->find(s.id);
                if (tel_it != current_telemetry_->end()) {
                    telemetry = &tel_it->second;
                }
            }
            if (telemetry == nullptr) {
                ImGui::TextDisabled("This strategy has emitted no telemetry");
            } else {
                ImGui::Indent();
                render_strategy_telemetry(*telemetry);
                ImGui::Unindent();
            }
        }

        const std::string trades_header =
            "Open trades (" + std::to_string(open_trades.size()) + ")###trades";
        if (ImGui::CollapsingHeader(trades_header.c_str(),
                                    ImGuiTreeNodeFlags_DefaultOpen) &&
            !open_trades.empty() &&
            ImGui::BeginTable("strategy_trades", 5,
                              ImGuiTableFlags_Borders |
                                  ImGuiTableFlags_RowBg)) {
            ImGui::TableSetupColumn("Symbol");
            ImGui::TableSetupColumn("Side");
            ImGui::TableSetupColumn("Qty");
            ImGui::TableSetupColumn("Open price");
            ImGui::TableSetupColumn("Age");
            ImGui::TableHeadersRow();
            for (const auto* trade : open_trades) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextUnformatted(trade->symbol.c_str());
                ImGui::TableSetColumnIndex(1);
                const bool is_long = trade->type == Core::TradeType::LONG;
                ImGui::TextColored(is_long ? Palette::ok : Palette::bad, "%s",
                                   is_long ? "LONG" : "SHORT");
                ImGui::TableSetColumnIndex(2);
                ImGui::TextUnformatted(trade->open_quantity.toString().c_str());
                ImGui::TableSetColumnIndex(3);
                ImGui::TextUnformatted(trade->open_price.toString().c_str());
                ImGui::TableSetColumnIndex(4);
                ImGui::TextUnformatted(
                    Format::age_ms(now_ms - trade->open_time_ms).c_str());
            }
            ImGui::EndTable();
        }

        const std::string orders_header =
            "Active orders (" + std::to_string(orders.size()) + ")###orders";
        if (ImGui::CollapsingHeader(orders_header.c_str()) &&
            !orders.empty() &&
            ImGui::BeginTable("strategy_orders", 5,
                              ImGuiTableFlags_Borders |
                                  ImGuiTableFlags_RowBg)) {
            ImGui::TableSetupColumn("Symbol");
            ImGui::TableSetupColumn("Side");
            ImGui::TableSetupColumn("Price");
            ImGui::TableSetupColumn("Qty");
            ImGui::TableSetupColumn("Age");
            ImGui::TableHeadersRow();
            for (const auto* order : orders) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextUnformatted(order->symbol.c_str());
                ImGui::TableSetColumnIndex(1);
                const bool is_buy = order->side == Core::OrderSide::BUY;
                ImGui::TextColored(is_buy ? Palette::ok : Palette::bad, "%s",
                                   is_buy ? "BUY" : "SELL");
                ImGui::TableSetColumnIndex(2);
                ImGui::TextUnformatted(order->price.toString().c_str());
                ImGui::TableSetColumnIndex(3);
                ImGui::TextUnformatted(order->quantity.toString().c_str());
                ImGui::TableSetColumnIndex(4);
                ImGui::TextUnformatted(
                    Format::order_age(order->create_timestamp, now_ms)
                        .c_str());
            }
            ImGui::EndTable();
        }

        const std::string signals_header =
            "Signals (" + std::to_string(signals.size()) + ")###signals";
        if (ImGui::CollapsingHeader(signals_header.c_str()) &&
            !signals.empty() &&
            ImGui::BeginTable("strategy_signals", 4,
                              ImGuiTableFlags_Borders |
                                  ImGuiTableFlags_RowBg)) {
            ImGui::TableSetupColumn("Symbol");
            ImGui::TableSetupColumn("Strength");
            ImGui::TableSetupColumn("Prediction");
            ImGui::TableSetupColumn("Age");
            ImGui::TableHeadersRow();
            for (const auto* sig : signals) {
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextUnformatted(sig->symbol.c_str());
                ImGui::TableSetColumnIndex(1);
                const double strength = sig->signal_strength.toDouble();
                ImGui::TextColored(strength >= 0 ? Palette::ok : Palette::bad,
                                   "%.6f", strength);
                ImGui::TableSetColumnIndex(2);
                ImGui::Text("%.6f", static_cast<double>(sig->prediction));
                ImGui::TableSetColumnIndex(3);
                ImGui::TextUnformatted(
                    Format::age_ms(now_ms - sig->event_time_ms).c_str());
            }
            ImGui::EndTable();
        }
    }
    ImGui::EndChild();

    end_pane();
}

}  // namespace Charting
