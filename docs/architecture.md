# Architecture

At a high level, KeronisEngine is three independent layers connected by thin seams:

```mermaid
flowchart LR
    D["1. Data & Features<br/>(market_data)"] --> E["2. Core Engine & Strategies<br/>(trading_engine + ONNX)"]
    E --> X["3. Execution<br/>(BacktestState / PaperExchange / Live Venues)"]
```

- **Data & Features (`market_data`)** ingests live WebSockets or Parquet files, maintains OHLCV datasets, and updates registered streaming C++ `StrategyStateMachine`s. It knows nothing about orders or accounts.
- **Core Engine & Strategies (`trading_engine`)** holds order books (`RingBufferBook`), best bid/ask (BBA) caches, inventory, risk limits, and your registered strategy callbacks + ONNX inference. It knows nothing about live sockets, PostgreSQL, or NATS.
- **Execution (`backtest_runner` or `live_infra`)** plugs into `Core::TradeTicker`: `BacktestTradeTicker` routes orders into `BacktestState` offline, while `LiveTradeTicker` routes orders through `Live::StateUpdater` to `PaperExchange`, native venue signers, or a proxy.

The rest of this page is the deep dive for engineers who want to understand the exact threading, memory layout, and live runtime mechanics.

## Core modules, data & persistence

### Trading Core
| Module | What it owns | Data & restart persistence |
|---|---|---|
| [`Core::Engine`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/trading_engine/include/market_making/engine.h) | Central singleton orchestrating strategies, market events, order/fill/cancel acks, inventory, risk, and snapshots | In-memory only (live state serialized by `Live::StateUpdater`) |
| [`Core::Strategy`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/trading_engine/include/market_making/strategy.h) & [`StrategyRegistry`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/trading_engine/include/market_making/strategy_registry.h) | Strategy config, per-symbol tickers, bound callbacks, and out-of-tree plugin registration (`KERONIS_REGISTER_STRATEGY`, `-DKERONIS_STRATEGY_DIRS`) | Config loaded from Postgres (live) or `config.json` (backtest) |
| [`Core::TradeTicker`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/trading_engine/include/market_making/ticker.h) | Per-symbol state: active orders/trades, lock-free `AtomicSignal`, rate limits, prediction-market outcome books | In-memory; orders & trades persisted via `Live::StateUpdater` disk snapshots |
| [`Core::OrderBook`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/trading_engine/include/market_making/dtypes/orderbook.h) & [`RingBufferBook`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/trading_engine/include/market_making/dtypes/ring_buffer_book.h) | Tick-indexed flat-array L2 order book with seqlock BBA fast path and O(1) updates | Ephemeral in-memory; rebuilt from venue WS snapshot on restart |
| [`Core::RiskEngine`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/trading_engine/include/market_making/dtypes/risk_engine.h) | Pre-trade exposure and notional governor across global, account, and symbol levels | Derived in-memory from restored orders, trades, and exchange inventory |

### Market Data & Bars
| Module | What it owns | Data & restart persistence |
|---|---|---|
| [`MarketDataStreams`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/market_data/include/market_data/market_data_streams.h) & [`MarketDataStreamManager`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/market_data/include/market_data/market_data_stream_manager.h) | WebSocket feed manager, zero-allocation BBA pipeline, and declarative live coverage reloads (`MarketDataCoverage`) | Reads `MARKET_DATA_COVERAGE_PATH` JSON; stream health cached in local SQLite |
| [`BarAggregator`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/market_data/include/market_data/bar_aggregator.h) & [`OhlcvDataset`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/market_data/include/market_data/ohlcv_dataset.h) (CLI: [`create_bars`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/market_data/tools/create_bars.cpp)) | Aggregates raw trade ticks into time, dollar-volume, or tick-count bars (live and offline) with columnar storage and lookahead-safe Parquet reads | Reads `$DATA_DIR_ROOT/raw/trades/<ex>/<mkt>/<sym>/parquets/`; writes `$DATA_DIR_ROOT/derived/bars/<ex>/<mkt>/<policy>/<sym>/` |
| [`MarketData::HistoricalReader`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/market_data/include/market_data/historical_reader.h) | Unified historical loader auto-detecting Parquet/SQLite for trades, OHLCV, Tardis L2/BBA, Polymarket trades, and funding | Read-only over `$DATA_DIR_ROOT` (`raw/` and `derived/` partitioned trees) |
| [`DataRecorder`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/market_data/include/market_data/data_recorder.h) | Lock-free writer persisting raw WebSocket stream frames and deduplicated strategy events to local disk | Appends raw recorded stream files under local storage |

### Features, ML Inference & Alternative Data
| Module | What it owns | Data & restart persistence |
|---|---|---|
| [`StrategyStateMachine`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/market_data/include/market_data/strategy_state_machine.h), [`StateMachineDispatcher`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/market_data/include/market_data/state_machine_dispatcher.h) & [`StateMachineSyncer`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/market_data/include/market_data/sm_syncer.h) | Stateful O(1) tick-level feature machines fanned out lock-free in live trading, with cold-start REST catch-up and warmup guards (`KERONIS_REGISTER_STATE_MACHINE`) | Checkpoints SM state + sync watermarks to local disk; resumes incrementally across restarts |
| [`historical_feature_gen`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/historical_feature_gen/src/main.cpp) | CLI binary replaying registered state machines over historical Parquet streams (`MergeIterator`) to build ML training sets | Reads `$DATA_DIR_ROOT`; writes feature Parquet panels + serialized SM state |
| [`OnnxModel`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/common/include/onnx_model.h) | Thread-safe in-process ONNX Runtime session wrapper for low-latency C++ inference | Loads versioned `.onnx` artifacts from local disk (or walk-forward `fold_schedule.json`) |
| [`AltDataManager`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/market_data/include/market_data/alt_data_manager.h) & [`CustomSeriesModule`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/market_data/include/market_data/custom_series_module.h) | Lock-free point-in-time (`as_of_ms`) alt-data snapshots: SEC filings/XBRL (`SecStore`), stock splits, Binance funding/L-S/status, and bring-your-own JSON/JSONL series (`KERONIS_REGISTER_ALT_DATA`) | Reads `$DATA_DIR_ROOT/alt/` & `raw/funding/`; atomic `shared_ptr` swap on file mtime change |

### Backtesting & Paper Trading
| Module | What it owns | Data & restart persistence |
|---|---|---|
| [`backtest_runner`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/backtest_runner/src/main.cpp) & [`Core::BacktestState`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/trading_engine/include/market_making/backtest_state.h) | Offline Parquet replay through the exact same strategy callbacks with resting-book fill and cancel-latency simulation (plus [`export_strategy_config`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/live_infra/tools/export_strategy_config.cpp)) | Reads `$DATA_DIR_ROOT` + `config.json`; writes `summary.json`, `trades.json`, `equity_curve.json` |
| [`Live::PaperExchange`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/live_infra/include/live_infra/paper_exchange.h) | Simulated live venue matching aggressor and resting maker orders against real-time depth and trade ranges before deploying real capital | Paper orders & trades persisted identically via `Live::StateUpdater` disk snapshots |

### Live Runtime, Venues & Ops
| Module | What it owns | Data & restart persistence |
|---|---|---|
| [`Live::StateUpdater`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/live_infra/include/live_infra/state_updater.h) | Main live trade loop, order routing, crash recovery, standby handoff, DB snapshots, and liveness heartbeats | Atomic local-disk `TradingState` snapshots (orders, trades, pending diffs) + local SQLite liveness/lock handoff; async Postgres snapshots |
| [`Live::AccountStreamManager`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/live_infra/include/live_infra/account_stream_manager.h) | Direct per-account private WebSocket streams with listen-key refresh, staleness watchdogs, and normalized order-update dispatch | Stateless; reconnects and reconciles open orders on startup |
| Live Control Plane ([`EngineSignal`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/trading_engine/include/market_making/dtypes/engine_signal.h), [`StrategyCommandInbox`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/trading_engine/include/market_making/strategy_commands.h), [`QuoteHolds`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/live_infra/include/live_infra/quote_holds.h)) | Acknowledged runtime instructions (`pull_quotes`, `remove_trade`, `stop_making_markets`, `alt_data_changed`) and crash-resumable strategy commands | Postgres tables (`engine_signal`, `engine_signal_ack`, `engine_health`, `strategy_command_*`) |
| Native C++ Venue Clients ([`PolymarketClient`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/common/include/trading/polymarket_client.h), [`HyperliquidClient`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/common/include/trading/hyperliquid_client.h), [`AsterClient`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/common/include/trading/aster_client.h)) | Direct C++ execution and EIP-712 signing for Polymarket, Hyperliquid (via bundled Rust [`hyperliquid_signer`](https://github.com/JNeuvonen/keronisengine/blob/main/src/rust/hyperliquid_signer/src/lib.rs)), and Aster | Stateless transport; credentials loaded from local accounts JSON / proxy |
| [`cpp_live_proxy`](https://github.com/JNeuvonen/keronisengine/blob/main/src/py/cpp_live_proxy/cpp_live_proxy/main.py) | Bundled Python FastAPI proxy for CCXT crypto exchanges, IBKR equities, user-data WebSockets, and Polymarket collateral rebalancing | Stateless HTTP/WS bridge; caches US equity reference catalog on disk |
| [`EngineControl::Server`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/engine_control_server/include/engine_control_server/server.h) | Embedded localhost HTTP server for inspecting live orders, inventory, and books, plus gated control endpoints | Stateless; reads live in-memory `Core::Engine` state |
| [`deploy/` Postgres Schema & Bootstrap](https://github.com/JNeuvonen/keronisengine/blob/main/deploy/schema.sql) | Relational schema and paper-trading seed templates for strategy configs, audit logs, and control-plane tables | PostgreSQL (off the hot path; never sole source of truth for in-flight orders) |

> **Why local disk persistence for live state?** Active orders, open trades (`TradingState`), feature state-machine checkpoints, and restart handoff locks live on local disk rather than an external database. That minimizes hard runtime dependencies on external services that can go down (such as a remote PostgreSQL server) and makes horizontal sharding trivial—each live box owns its own state internally without distributed coordination. PostgreSQL stays off the hot path for configs, audit snapshots, and durable control-plane commands.

The seam between core trading logic and execution is `Core::TradeTicker`: in `live_infra` each symbol uses `Live::LiveTradeTicker` (which routes orders through `Live::StateUpdater`), and in `backtest_runner` each symbol uses `Core::BacktestTradeTicker` (which routes orders into `Core::BacktestState`).

---

## Live runtime (`live_infra`)

In live and paper deployments, `Live::StateUpdater` is the process orchestrator (`RunTradeLoop()`).

```mermaid
flowchart TB
    subgraph MD ["market_data (independent module)"]
        MSM["MarketDataStreamManager<br/>(coverage config + WS streams)"]
        DS["DatasetsManager / OhlcvDataset<br/>(in-memory + Parquet)"]
        SMD["StateMachineDispatcher<br/>(BlockingConcurrentQueue + thread)"]
        SM["Registered StrategyStateMachines<br/>+ StateMachineSyncer (REST catch-up)"]
        MSM --> DS
        MSM --> SMD --> SM
    end

    subgraph SU ["live_infra — Live::StateUpdater"]
        Q["live_event_queue_<br/>(BlockingConcurrentQueue)"]
        CONS["live_event_consumer_loop<br/>(thread)"]
        LOOP["RunTradeLoop()<br/>(watchdogs, DB hot-sync, QuoteHolds,<br/>disk recovery, reconciliation)"]
        LTT["LiveTradeTicker<br/>(order submit / cancel)"]
        PE["PaperExchange<br/>(dedicated thread)"]
        EX["Native Signers<br/>(Hyperliquid Rust, Aster, Polymarket)<br/>or CCXT Proxy"]
        ASM["AccountStreamManager<br/>(private user-data WS)"]
    end

    subgraph CORE ["trading_engine — Core::Engine"]
        BOOK["RingBufferBook / BBA / Prices"]
        STRAT["Core::Strategy + TradeTickers<br/>(registered strategy callbacks + ONNX)"]
    end

    PG[("PostgreSQL<br/>(strategy rows, snapshots, engine_health)")]
    NATS[("NATS")]
    DISK[("Local Disk<br/>(state recovery + SQLite handoff lock)")]
    ECS["engine_control_server<br/>(localhost HTTP)"]

    MSM -- "live_event_callback" --> Q --> CONS
    CONS -- "BBA, L2, Polymarket" --> BOOK
    CONS -- "trades" --> PE
    SM -- "features" --> STRAT
    BOOK --> STRAT
    STRAT --> LTT
    LTT -- "paper strategies" --> PE
    LTT -- "live strategies" --> EX
    PE -- "fills / cancels" --> CORE
    ASM -- "fills / acks" --> CORE
    LOOP <--> PG
    LOOP <--> DISK
    LOOP --> NATS
    LOOP -- "reconcile / hot-sync / quote pulls" --> CORE
    ECS <--> CORE
```

### How the live process starts and hands off

`live_infra` is designed for cron-managed zero-downtime restarts:

1. **Startup & standby check (`main.cpp`):** Checks `program_start_time.db` and `heartbeat_cache.db` (SQLite). If an active instance has a fresh heartbeat and more than one cron interval left before `program_end_time`, the new standby exits immediately so a fresher standby inherits later.
2. **Warmup before lock (`StateUpdater`):** Starts `MarketDataStreamManager` (building in-memory OHLCV datasets and opening public WebSockets), starts `live_event_consumer_loop()` and `liveness_heartbeat_loop()`, initializes accounts and direct-signing clients, fetches prices and exchange info at low process priority.
3. **Lock acquisition & recovery (`RunTradeLoop`):** Acquires `/tmp/live_infra_state_lock`, checks free disk space, runs `recover_state_from_disk()` to restore open orders and trades, calls `Core::Engine::state_is_ready()`, and starts `PaperExchange`.
4. **Main control loop:** On each tick, bumps `last_main_loop_tick_ms_` (watched by the dead-man's-switch liveness thread) and runs periodic tasks:
   - `poll_strategy_rows()`: diffs PostgreSQL `strategy` / `trade_ticker` rows by fingerprint and hot-adds or updates strategies without restarting, carrying over `virtual_balance`, `stop_making_markets`, and `quotes_pulled`.
   - `poll_quote_holds()`: checks durable quote-pull state and (when `IS_PROD=1`) `quote_guard` heartbeat freshness in `engine_health`.
   - `poll_order_state_watchdog()`, `poll_inventory_state_watchdog()`, `poll_check_unacked_orders()`, `poll_check_failed_cancels()`, `poll_stall_orders_watchdog()`: reconciles local engine state against venue REST state alongside the real-time `AccountStreamManager` streams.
   - `poll_sync_state_to_disk()` and `write_db_entries_from_engine_snapshot()`: persists state to disk and PostgreSQL and publishes events to NATS.
5. **Graceful shutdown:** On `SIGTERM` (or when `PROGRAM_MAX_RUNTIME_MINUTES` elapses), `StateUpdater` pulls resting entry quotes (`QuotesPullReason::SHUTDOWN`), flushes state, and releases the file lock so the waiting standby takes over.

---

## Offline pipeline (`historical_feature_gen` & `backtest_runner`)

Neither offline binary uses `live_infra`, PostgreSQL, or NATS. Both read partitioned Parquet files under `DATA_DIR_ROOT` and link the same `StrategyStateMachine` and `Core::Strategy` registries.

```mermaid
flowchart LR
    PQ[("Partitioned Parquet<br/>OHLCV / Trades / L2")] --> HFG["historical_feature_gen<br/>(MergeIterator)"]
    HFG --> SM1["StrategyStateMachine"]
    SM1 --> TRAIN[("Parquet Feature Panels<br/>→ Train ONNX Model")]

    PQ --> BT["backtest_runner<br/>(config.json + BacktestState)"]
    TRAIN -. ".onnx" .-> ONNX["ONNX Runtime"]
    BT --> DS2["DatasetsManager + RingBufferBook"]
    BT --> SM2["Same StrategyStateMachine"]
    SM2 --> ONNX
    DS2 --> ENG["Core::Engine + BacktestTradeTicker"]
    ONNX --> ENG
    ENG --> BT
    BT --> OUT["summary.json<br/>trades.json<br/>equity_curve.json"]
```

### Parquet bar layout

OHLCV bar datasets live under:

```text
<DATA_DIR_ROOT>/derived/bars/<exchange>/<market_type>/time/<interval_ms>_ms/<SYMBOL>/parquets/year=YYYY/month=MM/day=DD/YYYY-MM-DD.parquet
```

Required columns (`ohlcv_dataset_tick.cpp`): `kline_open_time_ms` (int64), `kline_close_time_ms` (int64), `open_price`, `high_price`, `low_price`, `close_price`, `volume`, `quote_asset_volume` (float64), `number_of_trades` (int64), `taker_buy_base_volume`, `taker_buy_quote_volume` (float64).

---

## Key internals

### `RingBufferBook`

Order books (`trading_engine/include/market_making/dtypes/ring_buffer_book.h`) use a flat tick-indexed array hashed by `tick_idx & mask` rather than `std::map`:

- 16-byte POD slots (`uint32_t tick_tag`, `uint32_t updated_sec`, `double qty`); `tick_tag == 0` means empty, and tag mismatch rejects stale wrapped slots.
- 64-bit occupancy bitmap so depth walks (`get_bid_depth`, `get_ask_depth`) skip empty ranges with `__builtin_ctzll`.
- Heap-allocated with `std::make_unique_for_overwrite<RingPriceLevel[]>(N)` so untouched `mmap` pages take zero physical RAM until written.
- Runtime `window_bits`: 19 bits (524K slots, 16 MB virtual) for exchange books, 10 bits (1024 slots, ~32 KB) for Polymarket.
- Single-threaded `apply_bid` benchmarks at ~1.5 ns/op on an Intel Core Ultra 9 285K (`-O3 -fno-fast-math -ffp-contract=off -frounding-math`).

### Fill simulation: `BacktestState` vs `PaperExchange`

- **`BacktestState`** replays recorded Parquet events in timestamp order with configurable latency, maker/taker fees, swap leverage, and Polymarket queue-position notional (`order_queue_notional_accumulated`).
- **`PaperExchange`** runs on its own thread inside `live_infra`. Each paper order is evaluated as a taker at `ack + latency` against live/recorded depth (with `PAPER_SLIPPAGE_BPS`, default `3`), and any resting remainder is evaluated as a maker against resting quotes and subsequent trade prints; canceling an order stops later prints from filling it.

### Numerics and singleton notes

- All C++ targets compile with `-fno-fast-math -fno-strict-aliasing -ffp-contract=off -frounding-math`.
- Order quantities, fees, and realized PnL use `mpfr::mpreal` (`common/include/mpreal.h`), a clean-room Apache-2.0 wrapper over dynamically linked MPFR/GMP arbitrary-precision binary floating point.
- `Core::Engine` is a process-wide singleton matching the one-process-per-host deployment model; unit tests reset state explicitly between cases.
- `trading_engine` headers live under `include/market_making/` for historical continuity.
