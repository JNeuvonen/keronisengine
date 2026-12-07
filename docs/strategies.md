# Strategies

Strategies are plain C++ functions registered by name with `KERONIS_REGISTER_STRATEGY`. You keep your proprietary strategies in your own directory or private repo and compile them into KeronisEngine without editing any engine file.

!!! note "Bundled example strategies"
    The strategies shown below (`binance_onnx_perp`, `polymarket_digital`, `cross_venue_arb`, `sma_crossover`) are LLM-generated reference examples included to show human engineers and coding agents how to wire callbacks, locking, ONNX inference, and order construction. They are not production alpha—do not run them with real money.

## Building external strategies

Pass `-DKERONIS_STRATEGY_DIRS` (semicolon-separated) to `make build` or CMake:

```bash
make build KERONIS_STRATEGY_DIRS="/path/to/my_strategies;/path/to/my_state_machines"
```

Or via CMake directly:

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" \
  -DONNXRUNTIME_ROOT="$ORT" \
  -DKERONIS_STRATEGY_DIRS="/path/to/my_strategies;/path/to/my_state_machines"
cmake --build build -j"$(nproc)"
```

All `.cpp` files in those directories are compiled into `keronis_engine` and linked with `WHOLE_ARCHIVE` into `backtest_runner`, `live_infra`, and `historical_feature_gen` so static registration macros are never stripped.

### Minimal out-of-tree strategy template

Save as `/path/to/my_strategies/my_strategy.cpp` and build with `KERONIS_STRATEGY_DIRS=/path/to/my_strategies`:

```cpp
#include <mutex>
#include <optional>
#include <vector>

#include "market_data/bar_close_policy.h"
#include "market_making/strategy_helpers.h"
#include "market_making/strategy_registry.h"

namespace {

std::vector<Core::StrategyDecision> on_market_event(
    Core::Engine& engine, Core::Strategy& strategy,
    std::optional<Core::MarketEvent>) {
    std::vector<Core::StrategyDecision> decisions;
    for (auto& [symbol, ticker_ptr] : strategy.trade_tickers) {
        std::lock_guard<std::mutex> lock(ticker_ptr->trading_mutex);
        if (ticker_ptr->exchange_and_markets.empty()) continue;

        const auto& em = ticker_ptr->exchange_and_markets.front();
        const auto price = engine.get_price(symbol, em.exchange_name, em.market_type);
        if (!price.has_value() || *price <= 0.0) continue;

        if (!ticker_ptr->get_orders(false).empty()) continue;
        const auto trades = ticker_ptr->get_trades(false);

        Core::StrategyDecision decision;
        decision.symbol = symbol;
        if (trades.empty()) {
            Core::StrategyHelpers::submit_market_order(
                engine, strategy, *ticker_ptr, Core::OrderSide::BUY, *price,
                mpfr::mpreal(0.01), decision);
        }
        if (!decision.orders.empty()) decisions.push_back(std::move(decision));
    }
    return decisions;
}

void bind_my_strategy(Core::Strategy& strategy) {
    strategy.strategy_callback = on_market_event;
    strategy.compute_predictions_callback = [](Core::Engine&, Core::Strategy&) {};
    strategy.required_bar_types = {MarketData::BarClosePolicy::time_bars(60'000)};
}

}  // namespace

KERONIS_REGISTER_STRATEGY("my_strategy", bind_my_strategy);
```

---

## Binance Liquidation Cascade Buyer (Retired Production Reference)

Source: [`src/cpp/packages/strategies/binance_liquidation_cascade_buyer/binance_liquidation_cascade_buyer.cpp`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/strategies/binance_liquidation_cascade_buyer/binance_liquidation_cascade_buyer.cpp) · Runnable trainer & backtest: [`examples/binance_liquidation_cascade_buyer/`](https://github.com/JNeuvonen/keronisengine/tree/main/examples/binance_liquidation_cascade_buyer)

!!! warning "Retired early production strategy — educational reference only"
    This strategy is one of the earliest, simplest strategies that ran in production on Binance perpetuals, open-sourced as a complete end-to-end reference. Historical edges decay—do **not** run it with real capital without your own research, cost modeling, and out-of-sample validation.

What it demonstrates end to end:

1. **Multi-horizon bar features:** Computes 8 log-return features (`TechnicalAnalysis::log_rocp` over `1, 2, 4, 16, 48, 96, 288, 672` 15-minute bars) directly from `OhlcvDataset`.
2. **In-process ONNX inference:** Loads the `CASCADE_BUYER` `.onnx` model via `engine.get_model(...)` and scores the 8-element feature vector in `compute_predictions_callback`.
3. **Production execution lifecycle:** Maps predicted gross return through `MathUtils::power_mapping_with_start_ramp(...)` into a conviction-scaled position size, cancels expired orders (`expires_on_ms`), submits risk-checked `LIMIT` entries via `construct_order`, and exits after a 1-hour minimum hold once predicted return falls below entry.

Run it in one command:

```bash
# Instant offline synthetic cascade demo (trains a Ridge ONNX model locally)
make cascade-backtest

# Replay the retired prod ONNX weights (auto-downloaded + SHA-256 verified from
# release example-models-v1, training cutoff 2024 start) out-of-sample on real
# public Binance Vision 15m klines (XRPUSDT, SOLUSDT, 2024+ OOS; no API key).
# Opens the native ImGui/GLFW dashboard when a display is present (pass --no-gui for headless):
PYTHON=.venv/bin/python ./examples/binance_liquidation_cascade_buyer/run.sh --binance
```

---

## Binance ONNX Perp

Source: [`src/cpp/packages/strategies/binance_onnx_perp/binance_onnx_perp.cpp`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/strategies/binance_onnx_perp/binance_onnx_perp.cpp)

This example shows the standard predictive-model loop on crypto perpetuals:

1. **Streaming features:** Reads rolling taker-flow features from the registered `windowed_taker_flow` state machine.
2. **In-process ONNX scoring:** Loads the `.onnx` artifact from `strategy.strategy_config.strategy_models`, calls `model->predict(*features)` in `compute_predictions_callback`, and publishes the latest score lock-free via `ticker->atomic_signal_main.store(score, now_ms)`.
3. **Risk-checked execution:** `on_market_event` reads `atomic_signal_main.load()`, enters long via `Core::StrategyHelpers::submit_market_order` when `score > kEnterThreshold`, and exits via `Core::StrategyHelpers::close_trade_market` when `score < kExitThreshold`.

Runs in `live_infra` (`PaperExchange` or live Binance via `CCXT_PROXY_BASE_URL`) when `windowed_taker_flow` is enabled in `MD_STATE_MACHINES`. In `backtest_runner`, strategies read `OhlcvDataset` bars, order books, or precomputed `market_data.predictions` via `ApplyPrecomputedPredictionsCallback`.

```cpp
void compute_predictions(Core::Engine& engine, Core::Strategy& strategy) {
    auto sm = MarketData::StateMachineDispatcher::get_instance().get_machine(
        "windowed_taker_flow");
    if (!sm) return;

    auto features = sm->emit_state();
    if (!features || features->empty()) return;

    float score = 0.5f;
    if (!strategy.strategy_config.strategy_models.empty()) {
        auto model = get_or_load_model(
            strategy.strategy_config.strategy_models.front().path_to_model);
        if (model && features->size() == model->get_input_size()) {
            score = model->predict(*features);
        }
    }

    const long long now_ms = engine.get_time();
    for (auto& [symbol, ticker] : strategy.trade_tickers) {
        ticker->atomic_signal_main.store(score, now_ms);
    }
}
```

---

## Polymarket Digital Options

Source: [`src/cpp/packages/strategies/polymarket_digital/polymarket_digital.cpp`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/strategies/polymarket_digital/polymarket_digital.cpp)

This flagship example shows cross-venue digital options market making / high-frequency pricing on short-dated YES/NO binary markets:

1. **Cross-venue reference price:** Declares `binance:swap` in `strategy.signal_exchanges` and reads live spot via `engine.get_price(ticker->underlying_symbol, "binance", "swap")`.
2. **Fair probability:** Computes `P(S_T > K)` from spot, `ticker->strike_price`, and remaining time to `ticker->event_end_time_ms` (replace `fair_prob_yes()` with `OnnxModel::predict()` to plug in an ML probability model).
3. **Native CLOB execution:** Iterates outcomes (`0 = Yes`, `1 = No`), checks `get_outcome_exchange_inventory(outcome)` and `read_outcome_bba(outcome)`, rounds to `order_price_min_tick_size`, and submits a risk-checked `LIMIT` buy tagged with `o.is_prediction_market_order = true`, `o.clob_id`, and `o.outcome_name`.

```cpp
const double p_yes =
    fair_prob_yes(*spot, ticker->strike_price, remaining_ms / 1000.0);
const double fair[2] = {p_yes, 1.0 - p_yes};
const double tick = ticker->order_price_min_tick_size.load();

for (int outcome = 0; outcome < 2; ++outcome) {
    if (ticker->get_outcome_exchange_inventory(outcome) >= kMaxOutcomePos) continue;
    const auto bba = ticker->read_outcome_bba(outcome);
    if (!bba || bba->best_ask <= 0.0) continue;

    const double edge = fair[outcome] - bba->best_ask;
    if (edge < kMinEdge) continue;

    // Construct risk-checked LIMIT order, set clob_id + outcome_name, and mark for submission.
}
```

---

## Cross-Venue Arbitrage

Source: [`src/cpp/packages/strategies/cross_venue_arb/cross_venue_arb.cpp`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/strategies/cross_venue_arb/cross_venue_arb.cpp)

A minimal cross-venue lead-lag / spread arbitrage example. It subscribes to `binance:swap` via `strategy.signal_exchanges`, compares the live reference price against the traded venue (e.g., Hyperliquid or Aster), enters when the dislocation exceeds `kEntrySpreadBps`, and closes once the spread reverts below `kExitSpreadBps`.

---

## Quickstart example: SMA crossover

Source: [`src/cpp/packages/strategies/sma_crossover/sma_crossover.cpp`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/strategies/sma_crossover/sma_crossover.cpp)

A self-contained 5/20 moving-average crossover on 1-minute bars used by `examples/quickstart_backtest/run.sh`. It requires no external model or state machine, making it the fastest smoke test for verifying a fresh build.

## How the callbacks work

- `strategy.strategy_callback`: invoked on market events and periodic state polls. Returns a vector of `Core::StrategyDecision` containing new orders and cancellations.
- `strategy.compute_predictions_callback`: invoked to pull streaming features from a registered `StrategyStateMachine`, score ONNX models, and write lock-free signals (`atomic_signal_main`).
- `strategy.required_bar_types`: declares which bar intervals (`BarClosePolicy`) the strategy needs.
- `strategy.signal_exchanges`: declares additional venues whose market data the strategy reads without trading on them (e.g. reading Binance perp prices while trading Polymarket).

## Rules to follow

- **Lock the ticker:** Always hold `std::lock_guard<std::mutex> lock(ticker->trading_mutex)` before reading `get_orders(false)` / `get_trades(false)` or constructing orders. For prediction-market strategies with dynamic markets, also hold `strategy.lock_on_pred_market_strat()` while iterating `strategy.trade_tickers`.
- **Always use `construct_order` (or `StrategyHelpers`):** `construct_order` enforces directional exposure caps, order-rate limits, reduce-only mode, and quote-pull gates automatically.
- **Quote holds (`quotes_pulled`):** When a quote hold is active (manual pull, stale `quote_guard` heartbeat, or `SIGTERM` shutdown), resting `LIMIT` / `LIMIT_MAKER` entry orders are refused and active resting entries are canceled, while close orders and `IOC`/`FOK`/`MARKET` orders are still allowed.

## Bundled reference strategies

- **`binance_liquidation_cascade_buyer`**: Retired early production Binance perpetuals dip/cascade buyer (8 multi-horizon 15m `log_rocp` features → in-process ONNX → sizing ramp, limit expiry, hold-duration exits), with reproducible trainer & backtest in `examples/binance_liquidation_cascade_buyer/`.
- **`polymarket_digital`**: Polymarket short-dated digital options market making (Binance reference price → fair probability → native Polymarket CLOB execution).
- **`binance_onnx_perp`**: Binance perpetuals predictive-model strategy (`WindowedTakerFlowSM` → `OnnxModel::predict()` → `Core::StrategyHelpers`).
- **`cross_venue_arb`**: Cross-venue lead-lag / spread arbitrage between Binance perpetuals and a traded execution venue.
- **`sma_crossover`**: 5/20 moving-average crossover on 1-minute bars (used by the quickstart backtest).
- **`test_quoter`**, **`test_taker`**, **`test_market_maker`**: Minimal order-routing test harnesses.
- **`discretionary`**: Command-driven execution with stops and take-profits.
