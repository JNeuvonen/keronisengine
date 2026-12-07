# Frequently Asked Questions

Engineering answers on reliability, order/trade tracking, crash recovery, safety controls, monitoring, and train–serve parity in KeronisEngine.

## Motivation & Scope

### What is the best way to explore this codebase and get answers?

Open the repository in your favorite AI coding harness (**Claude Code**, **Codex**, **Antigravity**, **Cursor**, etc.) or point it at [`llms-full.txt`](https://engine.keronis.ai/llms-full.txt). Because the entire engine is self-contained C++20 with explicit locking invariants and clean module boundaries, a coding agent reading the source directly is the fastest and most accurate way to trace how anything works, answer venue or config questions, and scaffold out-of-tree strategies against your own alpha.

### Why open-source a production trading engine?

We believe the infrastructure around executing signals is becoming practically free in the era of AI—the real value lies in finding alpha, and executing it is no longer the hard part. Open-sourcing the engine doesn't give away proprietary strategies (those stay private out-of-tree via `-DKERONIS_STRATEGY_DIRS`), while making the core infrastructure cleaner, better audited, and useful to other systematic traders and engineers.

### What is KeronisEngine *not* built for?

- **Model training or alpha discovery.** It ships no training framework—train in Python/PyTorch/LightGBM/etc., export to ONNX, and let the engine handle feature parity and execution.
- **No-code retail trading.** Expect to write C++20 strategies (or use a coding agent against `llms-full.txt`).

---

## Order Tracking, State & Crash Recovery

### How are open orders and trades tracked, and how do they survive a crash or restart?

Each symbol's `Core::TradeTicker` tracks active `Core::Order` and `Core::Trade` objects behind a per-ticker `trading_mutex`. By default, fills from one signal aggregate into a single `Core::Trade` (with weighted entry, fees, and realized PnL); setting `is_individual_fill_individual_trade = true` creates an independent `Core::Trade` per enter fill with its own open price, TP, and FIFO slot.

In `live_infra`, `Live::StateUpdater` periodically writes atomic local-disk snapshots of `Live::TradingState` (active orders, open trades, pending diffs, and discretionary settlements). On restart, `recover_state_from_disk()` restores that state before `Core::Engine::state_is_ready()` is set, and the reconciliation watchdogs immediately reconcile restored orders and positions against the venue's REST state.

### Why persist live state on local disk instead of PostgreSQL?

Two reasons:

1. **Minimal blast radius:** If a remote PostgreSQL server or network link goes down, the live process still owns its full in-flight order/trade state locally and can restart and recover without waiting on an external database.
2. **Trivial horizontal sharding:** Each live host holds its own `TradingState`, state-machine checkpoints, and `$DATA_DIR_ROOT` internally—spinning up another box for a different venue or symbol set requires zero distributed locking or shared state coordination.

PostgreSQL stays off the hot path for strategy configs, audit snapshots, and durable control-plane commands (`engine_signal`, `QuoteHolds`, `StrategyCommandStore`).

### How does the engine handle exchange inconsistency (transient "order not found", missed WS fills, or failed cancels)?

Never trust a single WebSocket stream or a single REST error:

- **Two-phase missing-order confirmation:** `StateUpdater::confirm_order_not_found(order_key)` requires a second venue "not found" response at least `ORDER_NOT_FOUND_CONFIRM_MS` after the first before dropping an order—preventing transient exchange eventual-consistency lag from deleting live resting orders.
- **Private WS ack watchdog:** `note_order_accepted_by_venue(account_id)` starts a 90-second expectation that an accepted order shows up on `AccountStreamManager`'s user-data WebSocket.
- **Periodic REST watchdogs:** Alongside `AccountStreamManager`, `RunTradeLoop()` continuously runs `poll_order_state_watchdog()`, `poll_inventory_state_watchdog()`, `poll_check_unacked_orders()`, `poll_check_failed_cancels()`, and `poll_stall_orders_watchdog()` to reconcile local state against exchange truth.

### How do zero-downtime restarts work without two processes double-quoting?

`live_infra` uses a cron-managed standby handoff backed by local SQLite and a file lock (see [Architecture](architecture.md)):

1. On boot, `main.cpp` checks `program_start_time.db` and `heartbeat_cache.db` (SQLite). If an active instance has a fresh heartbeat and plenty of runtime left, the new process exits immediately.
2. When a handoff window approaches, the standby warms up `MarketDataStreamManager`, public WebSockets, OHLCV datasets, and exchange metadata *before* acquiring the lock.
3. The active process receives `SIGTERM` (or hits `PROGRAM_MAX_RUNTIME_MINUTES`), pulls resting entry quotes (`QuotesPullReason::SHUTDOWN`), flushes `TradingState` to disk, and releases `/tmp/live_infra_state_lock`.
4. The waiting standby acquires `/tmp/live_infra_state_lock`, runs `recover_state_from_disk()`, marks `Core::Engine::state_is_ready()`, and resumes quoting. Two processes never hold the state lock at the same time.

---

## Safety, Risk & Failure Modes

### How are resting orders protected from being left unwatched?

Multiple layers prevent orphaned orders from sitting on an exchange book when the engine stalls, shuts down, or loses monitoring:

- **In-process liveness watchdog:** `RunTradeLoop()` updates `last_main_loop_tick_ms_` on every iteration; a dedicated liveness thread monitors it and flags/aborts if the main loop stalls past the threshold.
- **Durable kill switch (`QuoteHolds`):** Built into `live_infra`. Inserting a `pull_quotes` row into Postgres `engine_signal` cancels resting entry orders and blocks new entries globally or per `strategy_id`. Because `QuoteHolds` reads live state (`expires_at > NOW()`) rather than one-shot acknowledged commands, a restarted process stays halted until the hold expires or a `resume_quotes` row is written.
- **External watchdog hook (`quote_guard`):** When `IS_PROD=1`, live non-paper strategies fail closed and cancel resting entries if the `engine_health` heartbeat row for `engine_instance = 'quote_guard'` is older than `kGuardStaleMs` (`15000` ms). This repository implements the engine-side enforcement hook; an external watchdog daemon (to cancel exchange orders out-of-band if the host itself dies) is not shipped here and is left to your deployment environment.
- **Precedence:** `SHUTDOWN` > `PULL_SIGNAL` > `GUARD_STALE`.

### How are pre-trade risk limits, startup safety, and cancel priority enforced?

- **Pre-trade risk:** `Core::RiskEngine` checks global, per-account, and per-symbol exposure and notional caps before constructing a valid `Core::Order`.
- **Fail-closed startup:** If venue symbol metadata fails to load on boot, `SymbolInfoUnavailable` aborts strategy construction rather than starting a tickerless strategy that could orphan disk-restored trades.
- **Cancel isolation:** `order_thread_pool` (default `64`, `ENGINE_ORDER_THREADS`) and `cancel_order_thread_pool` (default `32`, `ENGINE_CANCEL_THREADS`) are separate fixed pools from strategy and prediction workers, so an order burst cannot block cancels. At 100 ms REST RTT, `32` cancel workers handle ~320 cancels/sec without queuing on multi-symbol pulls (all pools are tunable via `ENGINE_*_THREADS`; see [Configuration](configuration.md)).

### How are floating-point rounding and PnL/quantity drift avoided?

- Every C++ target compiles with strict IEEE-754 flags (`-fno-fast-math -fno-strict-aliasing -ffp-contract=off -frounding-math`) so behavior is identical across compilers and optimization levels.
- Order quantities, fees, and realized PnL use `mpfr::mpreal` over dynamically linked MPFR/GMP arbitrary-precision arithmetic, avoiding cumulative decimal/binary rounding drift across partial fills.

### Can strategy configs be hot-reloaded live without dropping open positions?

Yes. `poll_strategy_rows()` diffs PostgreSQL `strategy` and `trade_ticker` rows by fingerprint. When a row changes, `live_infra` waits until `strategy.is_idle()` (neither predictions nor decision callbacks running), then transfers live tickers, orders, trades, and positions via `adopt_runtime_state()` and `adopt_moving_state()`, carrying over `virtual_balance`, `stop_making_markets`, and `quotes_pulled`. Strategies where `registers_own_state_machine()` is true are never rebuilt live so duplicate state machines are never registered under the same name.

---

## Parity, Feeds & Isolation

### How do you prevent train–serve skew and lookahead bias?

- **Feature parity:** For `O(1)` tick-level features, you write one C++ `StrategyStateMachine` class. `historical_feature_gen` replays Parquet through that exact class to build training datasets, and `live_infra` runs the same compiled class on live ticks via `StateMachineDispatcher`. For bar-based strategies, `create_bars` and live `BarAggregator` share the same aggregation logic.
- **Lookahead-safe disk scans:** `OhlcvDataset::read_full_history_from_disk(from_inclusive, to_exclusive)` requires an explicit `to_exclusive` cutoff and enforces row-level truncation after Parquet partition pruning so monthly files never leak future bars.
- **Point-in-time alt-data:** `AltDataManager` and `CustomSeriesModule` enforce `available_ts_ms <= as_of_ms` on every query and return `std::nullopt` for unprovisioned/missing keys rather than silently returning zero. See [Data & Alt-Data](data-and-alt-data.md).

### What happens to bars and streaming features when a market-data WebSocket drops?

- **Bars (`BarAggregator`):** `live_trade_stream_disconnected_reset(...)` clears affected open bars so partial bars are never committed; on reconnect, `BarAggregator` gap-fills from the last persisted cursor via REST.
- **State machines (`StateMachineSyncer`):** Buffers live events during catch-up, REST-backfills unsynced `SMMarketDataDependency` streams, persists checkpoints + watermarks to local disk, and emits rate-limited `SM_WARMUP_TIMEOUT` alerts while a machine is unsynced so strategies can stay gated until warmup completes.

### How is paper trading isolated from live capital, and how are paper fills modeled?

Paper strategies route through `Live::PaperExchange` on a dedicated `std::jthread` inside `live_infra`—they never touch live venue signing or submission paths. Against live feeds:

- Taker orders evaluate at `ack + latency` against live depth snapshots with `PAPER_SLIPPAGE_BPS` (default `3`).
- Resting remainders fill as maker against resting quotes and subsequent trade prints.
- Calling `cancel()` freezes the order's `TradeRange` immediately so late prints can never fill a canceled order, and `closed_` tracks closed/canceled IDs so disk-restored orders are never re-adopted on restart.

See [Core Primitives & Invariants](core-primitives.md) and [Live & Paper Trading](live-and-paper.md).

### Does KeronisEngine ship with alpha or model training, and how do I keep my strategies private?

No. The bundled strategies (`binance_onnx_perp`, `polymarket_digital`, `cross_venue_arb`, `sma_crossover`) are LLM-generated reference examples showing how to wire callbacks, locking, ONNX inference, and order construction—not profitable production alpha. You train your models in whatever stack you prefer (LightGBM, XGBoost, PyTorch, etc.) and export to `.onnx`.

To keep your strategies and state machines private while pulling upstream updates, put them in your own directory or private repo, register them with `KERONIS_REGISTER_STRATEGY` / `KERONIS_REGISTER_STATE_MACHINE` / `KERONIS_REGISTER_ALT_DATA`, and pass `-DKERONIS_STRATEGY_DIRS="/path/to/private"` to CMake without forking this repository. See [Strategies](strategies.md).

---

## Venues, Equities & Practical Operations

### How does cross-venue execution work (e.g. signal on Binance, execute on Polymarket or Hyperliquid)?

Every strategy callback receives `Core::Engine&`, so it can read prices, books, or state machines from any subscribed venue (`engine.get_price(symbol, "binance", "swap")`, `StateMachineDispatcher::get_machine(...)`) while submitting orders on a different venue's `Core::TradeTicker`. See `polymarket_digital` and `cross_venue_arb` in [Strategies](strategies.md).

### What happens when an exchange rate-limits you (HTTP 429 / 418)?

`RateLimiter` (`src/cpp/packages/common/include/rate_limiter.h`) enforces per-`<exchange>:<market_type>` rate limits by combining reactive 429/418 cooldowns with fair non-blocking token-bucket pacing across request classes, alongside per-ticker order-frequency caps in `LiveTradeTicker`.

### Why is there a Python proxy (`cpp_live_proxy`) if the engine is C++?

Pragmatism. Latency-sensitive venues (Polymarket CLOB, Hyperliquid, Aster) run natively in C++/Rust directly inside `live_infra`. Long-tail CCXT exchanges (Binance, Bybit, OKX, Gate.io, Bitget, Coinbase) and US equities via Interactive Brokers (`ibapi`) live in the optional FastAPI `cpp_live_proxy` so you don't have to re-implement and maintain a dozen REST/WebSocket dialects in C++.

### How are US equity stock splits and recycled tickers handled without lookahead bias?

Tickers get recycled after delistings, so SEC filings and XBRL facts are keyed by immutable CIK via point-in-time `SymbolCikResolver` (`cik_for(symbol, as_of_ms)` refuses ambiguous overlaps). Stock splits are served point-in-time via `UsEquityStockSplitsModule` and applied in-memory via `OhlcvDataset::rescale_for_split(cutoff_ms, ratio)` without leaking future splits backward. See [Data & Alt-Data](data-and-alt-data.md).

---

## Monitoring, Control & AI Agents

### How do I monitor a live engine and inspect or intervene without restarting?

- **Structured telemetry:** `live_infra` writes periodic engine snapshots, fill markouts, fills, and health heartbeats to PostgreSQL (`engine_health`, `engine_metric`, `strategy_health`, `state_machine_health`, `order_fill`, `markout`, `portfolio_tick_light`), optionally publishes live log batches to NATS, and writes rotating local disk logs.
- **Localhost HTTP control server:** Enable `ENABLE_ENGINE_CONTROL_SERVER=1` to inspect live orders, inventory, exposure, order books, and state machines over `/control/*` without restarting (mutating endpoints stay off unless `ENABLE_ENGINE_CONTROL_MUTATIONS=1`). See [Control Server API](control-server.md).
- **Runtime interventions:** Durable control-plane instructions (`pull_quotes`, `resume_quotes`, `remove_trade`, `stop_making_markets`, `alt_data_changed`, `strategy_command`) go through Postgres `engine_signal`.
- **Web dashboard:** We're considering open-sourcing our React live-monitoring dashboard as well, though it's straightforward to build your own—either as a small local process reading the disk state files (or `engine_control_server`), or on a separate box querying the PostgreSQL trades, snapshots, and health tables that `live_infra` writes.

### How well does this work with AI coding agents?

The codebase is straightforward to expand with AI coding agents—whether you're adding new strategies, `StrategyStateMachine`s, alt-data modules, or custom venue adapters. Because it's Apache-2.0 licensed and supports out-of-tree builds (`-DKERONIS_STRATEGY_DIRS`), you're free to extend or modify it privately for your own setup without ever pushing changes upstream. [`/llms.txt`](https://engine.keronis.ai/llms.txt) and [`/llms-full.txt`](https://engine.keronis.ai/llms-full.txt) let an agent load the full docs and invariants in one shot.

---

## Extending & Modifying the Engine

### What can I extend without forking the repository?

Three plugin seams compile out-of-tree via `-DKERONIS_STRATEGY_DIRS="/path/to/private"` (linked with `WHOLE_ARCHIVE` into `live_infra`, `backtest_runner`, and `historical_feature_gen`):

- **Strategies:** `KERONIS_REGISTER_STRATEGY` (see [Strategies](strategies.md)).
- **Streaming `O(1)` feature state machines:** `KERONIS_REGISTER_STATE_MACHINE` (see [State Machines & ONNX](state-machines.md)).
- **Alternative data modules:** `KERONIS_REGISTER_ALT_DATA` for typed C++ modules, or zero-C++ JSON/JSONL series via `CustomSeriesModule` (see [Data & Alt-Data](data-and-alt-data.md)).

### How do I add a new exchange, broker, or market-data feed?

- **CCXT exchanges:** supported through the bundled `cpp_live_proxy` without writing C++ execution code.
- **Native C++ execution:** implement a direct client (following `PolymarketClient`, `HyperliquidClient`, or `AsterClient`) and wire it into `CcxtProxy` / `LiveTradeTicker` + `AccountStreamManager` for private fills.
- **Public market-data feeds:** add a stream adapter in `MarketDataStreams` and a coverage entry in `MARKET_DATA_COVERAGE_PATH`. See [Custom Venues & Feeds](custom-venues.md).

### How do I safely modify core engine internals and test changes offline?

Start with [Core Primitives & Invariants](core-primitives.md) for the exact lock ordering (`trading_mutex`, `lock_on_pred_market_strat()`, `PaperExchange` lock order) and threading contracts.

- Run `make test` (270+ offline Catch2 tests covering `Core::Engine`, `RingBufferBook`, `PaperExchange`, `QuoteHolds`, state machines, and `create_bars`) and `make backtest` for fast local feedback.
- For deterministic integration tests without live venues, start `live_infra` with `ENABLE_ENGINE_CONTROL_SERVER=1` and `ENABLE_ENGINE_CONTROL_MUTATIONS=1` to inject synthetic market events, fills, and triggers over localhost HTTP (see [Control Server API](control-server.md)).
