// Reference strategy: Binance perpetuals liquidation-cascade / sharp-dip buyer.
//
// WARNING: This is a retired early production strategy open-sourced solely as
// an educational reference for wiring multi-horizon OhlcvDataset features,
// in-process ONNX inference, conviction-scaled sizing ramps, order expiry, and
// hold-duration exits in KeronisEngine. Historical edges decay — do NOT deploy
// this with real capital without your own research, cost modeling, and
// out-of-sample validation.

#include <array>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "chrono_utils.h"
#include "market_data/bar_types_constant.h"
#include "market_data/dataset_manager.h"
#include "market_data/utils.h"
#include "market_making/dtypes/market_event.h"
#include "market_making/dtypes/prediction.h"
#include "market_making/dtypes/strategy_decision.h"
#include "market_making/engine.h"
#include "market_making/strategy.h"
#include "market_making/strategy_registry.h"
#include "market_making/ticker.h"
#include "math_utils.h"
#include "onnx_model.h"
#include "strategies/common/utils.h"
#include "technical_analysis.h"

namespace {

constexpr const char* kModelName = "CASCADE_BUYER";
constexpr long long kBarIntervalMs = 900'000;      // 15m bars
constexpr long long kMinTimeToCloseMs = 60'000;    // avoid trading in last 60s
constexpr long long kMinHoldDurationMs = 3'600'000;  // 1h minimum hold
constexpr long long kEntryOrderTtlMs = 30'000;
constexpr long long kExitOrderTtlMs = 60'000;
constexpr double kMinOrderNotionalUsdt = 5.0;
constexpr double kLiveMaxOrderNotionalUsdt = 5'000.0;
constexpr size_t kMinRequiredBars = 700;

constexpr std::array<int, 8> kLookbackPeriods = {1, 2, 4, 16, 48, 96, 288, 672};

double prediction_to_sizing_coeff(double prediction) {
    return MathUtils::power_mapping_with_start_ramp(
        prediction, 1.002, 0.0, 1.0025, 1.0, 2.0, 0.5, true);
}

void cancel_expired_orders(long long now_ms, Core::StrategyDecision& decision,
                           Core::Engine& engine, Core::TradeTicker& ticker) {
    for (auto& order : ticker.get_orders(false)) {
        if (order.expires_on_ms < now_ms && !ticker.is_cancel_already_sent(order)) {
            ticker.mark_order_to_be_cancelled(engine, order, decision);
        }
    }
}

void maybe_submit_entry_order(long long now_ms, Core::Engine& engine,
                              Core::Strategy& strategy,
                              Core::StrategyDecision& decision,
                              Core::TradeTicker& ticker,
                              const Core::Signal& signal,
                              const mpfr::mpreal& sizing_coeff_delta) {
    if (!engine.is_backtest &&
        engine.get_time_to_next_kline_close(kBarIntervalMs) < kMinTimeToCloseMs) {
        return;
    }

    const auto notional =
        strategy.get_strategy_trade_size(engine, "binance", "swap") *
        sizing_coeff_delta;
    if (notional <= kMinOrderNotionalUsdt) return;

    const auto price = engine.get_price(ticker.symbol, "binance", "swap");
    if (!price.has_value() || *price <= 0.0) return;

    Core::CreateOrderParams params{
        .symbol = ticker.symbol,
        .type = Core::OrderType::LIMIT,
        .side = Core::OrderSide::BUY,
        .price = engine.is_backtest ? signal.price : *price * 1.001,
        .prediction = signal,
        .quantity = notional / *price,
        .exchange_name = "binance",
        .market_type = "swap",
        .strategy_id = strategy.strategy_config.id,
        .expires_on_ms = now_ms + kEntryOrderTtlMs,
        .sizing_coeff_delta = sizing_coeff_delta,
        .trade_id = std::nullopt,
        .reduce_only = false,
        .timestamp = now_ms,
        .quote_asset = ticker.quote_asset,
        .base_asset = ticker.base_asset,
        .allowed_to_bypass_risk_engine = false,
        .must_pass_min_notional_filter = true,
        .is_trade_close_order = false,
        .maximum_notional_quantity =
            engine.is_backtest ? std::numeric_limits<double>::infinity()
                               : kLiveMaxOrderNotionalUsdt,
        .position_side = Core::PositionSide::LONG_SIDE};

    auto [result, order] = ticker.construct_order(engine, strategy, params);
    if (result != Core::OrderConstructionResult::VALID || !order.has_value()) {
        return;
    }
    ticker.mark_order_to_be_created(engine, *order, decision, strategy);
}

bool should_close_trade(Core::Engine& engine, const Core::Trade& trade,
                        const Core::Signal& signal) {
    if (!trade.prediction.has_value()) return false;
    return Core::is_trade_hold_duration_passed_rounded_klines(
               trade.open_time_ms, engine.get_time(), kBarIntervalMs,
               kMinHoldDurationMs) &&
           signal.prediction < trade.prediction->prediction;
}

void maybe_submit_close_orders(long long now_ms, Core::Engine& engine,
                               Core::Strategy& strategy,
                               Core::StrategyDecision& decision,
                               Core::TradeTicker& ticker,
                               const Core::Signal& signal) {
    if (!engine.is_backtest &&
        engine.get_time_to_next_kline_close(kBarIntervalMs) < kMinTimeToCloseMs) {
        return;
    }

    const auto price = engine.get_price(ticker.symbol, "binance", "swap");
    if (!price.has_value() || *price <= 0.0) return;

    for (const auto& trade : ticker.get_trades(false)) {
        const auto remaining = ticker.get_trade_remaining_qty(trade);
        if (remaining <= 0 || !should_close_trade(engine, trade, signal)) {
            continue;
        }

        Core::CreateOrderParams params{
            .symbol = ticker.symbol,
            .type = Core::OrderType::LIMIT,
            .side = Core::OrderSide::SELL,
            .price = engine.is_backtest ? signal.price : *price * 0.999,
            .prediction = signal,
            .quantity = remaining,
            .exchange_name = "binance",
            .market_type = "swap",
            .strategy_id = strategy.strategy_config.id,
            .expires_on_ms = now_ms + kExitOrderTtlMs,
            .sizing_coeff_delta = remaining / trade.open_quantity,
            .trade_id = trade.id,
            .reduce_only = false,
            .timestamp = now_ms,
            .quote_asset = ticker.quote_asset,
            .base_asset = ticker.base_asset,
            .allowed_to_bypass_risk_engine = true,
            .must_pass_min_notional_filter = true,
            .is_trade_close_order = true,
            .maximum_notional_quantity =
                engine.is_backtest ? std::numeric_limits<double>::infinity()
                                   : kLiveMaxOrderNotionalUsdt,
            .position_side = Core::PositionSide::LONG_SIDE};

        auto [result, order] = ticker.construct_order(engine, strategy, params);
        if (result != Core::OrderConstructionResult::VALID || !order.has_value()) {
            continue;
        }
        ticker.mark_order_to_be_created(engine, *order, decision, strategy);
    }
}

void compute_ticker_prediction(OnnxModel& model, Core::Engine& engine,
                               Core::Strategy& strategy,
                               Core::TradeTicker& ticker,
                               MarketData::Store& dataset_store) {
    const auto key = ::MarketData::get_derived_bars_base_dir(
        ticker.symbol, "binance", "swap", MarketData::FIFTEEN_MINUTES_TIME_BAR,
        true);
    const auto dataset_opt =
        dataset_store.get_synced_ohlcv_dataset(key, engine.is_backtest);
    if (!dataset_opt.has_value()) return;

    const auto& dataset = *dataset_opt;
    if (dataset->get_kline_count() < kMinRequiredBars) return;

    const auto latest_close_ms = dataset->get_latest_bar_close_time_ms();
    if (!latest_close_ms.has_value()) return;

    if (!engine.is_backtest &&
        !ChronoUtils::is_two_ts_on_same_interval(
            engine.get_time(), *latest_close_ms,
            strategy.strategy_config.candle_interval_ms)) {
        return;
    }
    if (!strategy.is_ready_to_run_new_prediction({dataset})) return;

    std::vector<float> features;
    features.reserve(kLookbackPeriods.size());
    for (int period : kLookbackPeriods) {
        auto val = dataset->compute_feature([&](MarketData::OhlcvDataset*) {
            return TechnicalAnalysis::log_rocp(
                std::span<const double>{dataset->close_prices}, period);
        });
        if (!val.has_value()) return;
        features.push_back(static_cast<float>(*val));
    }

    const float pred = model.predict(features);
    const auto signal = ::Core::from_prediction(
        pred, dataset->get_latest_price(), *latest_close_ms, engine,
        strategy.strategy_config.id,
        [](float p) { return prediction_to_sizing_coeff(p); });

    ticker.add_signal(signal, strategy);
    strategy.update_last_prediction_ts({dataset});
    engine.add_signal_log(signal, ticker.symbol, strategy.strategy_config.id);
}

void compute_predictions(Core::Engine& engine, Core::Strategy& strategy) {
    strategy.update_dataset_store();
    auto dataset_store = strategy.get_dataset_store();
    if (!dataset_store.has_value()) {
        dataset_store =
            ::MarketData::DatasetsManager::get_instance().copy_store();
    }

    std::string model_path;
    for (const auto& m : strategy.strategy_config.strategy_models) {
        if (m.name == kModelName) {
            model_path = m.path_to_model;
            break;
        }
    }
    if (model_path.empty() && !strategy.strategy_config.strategy_models.empty()) {
        model_path = strategy.strategy_config.strategy_models.front().path_to_model;
    }
    if (model_path.empty()) return;

    auto model_opt = engine.get_model(strategy.strategy_config.id, model_path);
    if (!model_opt.has_value()) return;

    for (auto& [symbol, ticker] : strategy.trade_tickers) {
        compute_ticker_prediction(model_opt->get(), engine, strategy, *ticker,
                                  *dataset_store);
    }
}

std::vector<Core::StrategyDecision> on_market_event(
    Core::Engine& engine, Core::Strategy& strategy,
    std::optional<Core::MarketEvent>) {
    std::vector<Core::StrategyDecision> decisions;
    const long long now_ms = engine.get_time();

    for (auto& [symbol, ticker] : strategy.trade_tickers) {
        std::lock_guard<std::mutex> lock(ticker->trading_mutex);
        Core::StrategyDecision decision;
        decision.symbol = symbol;

        if (const auto signal = ticker->get_prediction(); signal.has_value()) {
            cancel_expired_orders(now_ms, decision, engine, *ticker);

            if (engine.is_backtest ||
                ChronoUtils::is_two_ts_on_same_interval(
                    now_ms, signal->bar_close_time_ms,
                    strategy.strategy_config.candle_interval_ms)) {
                ticker->ack_signal_ready_for_trading(*signal);

                const double target_coeff =
                    prediction_to_sizing_coeff(signal->prediction);
                const mpfr::mpreal current_coeff =
                    ticker->get_sizing_coeff_deltas() +
                    ticker->get_enter_order_sizing_coeff_deltas();
                const mpfr::mpreal delta = target_coeff - current_coeff;

                if (delta > 0) {
                    maybe_submit_entry_order(now_ms, engine, strategy, decision,
                                             *ticker, *signal, delta);
                }

                maybe_submit_close_orders(now_ms, engine, strategy, decision,
                                          *ticker, *signal);
            }
        }

        if (!decision.cancelled_orders.empty() || !decision.orders.empty() ||
            !decision.updated_orders.empty()) {
            decisions.push_back(std::move(decision));
        }
    }
    return decisions;
}

void bind_binance_liquidation_cascade_buyer(Core::Strategy& strategy) {
    strategy.strategy_callback = on_market_event;
    strategy.compute_predictions_callback = compute_predictions;
    strategy.required_bar_types = {MarketData::FIFTEEN_MINUTES_TIME_BAR};
}

}  // namespace

KERONIS_REGISTER_STRATEGY("binance_liquidation_cascade_buyer",
                          bind_binance_liquidation_cascade_buyer);
