# KeronisEngine

[![CI](https://github.com/JNeuvonen/keronisengine/actions/workflows/ci.yml/badge.svg)](https://github.com/JNeuvonen/keronisengine/actions/workflows/ci.yml)
[![Docs](https://github.com/JNeuvonen/keronisengine/actions/workflows/pages.yml/badge.svg)](https://engine.keronis.ai/)
[![License: Apache-2.0](https://img.shields.io/badge/License-Apache_2.0-blue.svg)](LICENSE)

KeronisEngine is an open-source C++20 systematic trading stack for US equities, crypto, and prediction markets. You bring the alpha and train your own models; KeronisEngine handles everything from offline bar/feature dataset generation and backtesting to live paper trading, in-process ONNX inference, risk checks, and venue execution using the same C++ strategy code end to end.

Docs: **[engine.keronis.ai](https://engine.keronis.ai/)** ([Quickstart](https://engine.keronis.ai/quickstart/) · [Architecture](https://engine.keronis.ai/architecture/) · [llms.txt](https://engine.keronis.ai/llms.txt))

## Try It

Run [`binance_liquidation_cascade_buyer`](src/cpp/packages/strategies/binance_liquidation_cascade_buyer/binance_liquidation_cascade_buyer.cpp) — a retired strategy that ran in production with perfect train–serve parity — on 2024+ Binance data:

```bash
git clone https://github.com/JNeuvonen/keronisengine && cd keronisengine
export VCPKG_ROOT=/path/to/vcpkg && make build
python3 -m venv .venv && .venv/bin/pip install numpy pyarrow
./examples/binance_liquidation_cascade_buyer/run.sh --binance
```

No API keys needed — pulls the ONNX weights and public Binance klines automatically and opens the live GUI (`--no-gui` for headless). Prerequisites: [Quickstart](https://engine.keronis.ai/quickstart/).

> **Disclaimer:** This is not alpha that you should trade yourself—it is a retired strategy included purely as a realistic example you can get up and running quickly on historical data.

![KeronisEngine backtest dashboard](docs/assets/dashboard.png)

## Core Features

- Able to run all of US equities raw trade and BBA feeds (plus crypto L2) on a single $100/month Hetzner box
- Able to trade any trading strategy (HFT MM, arb, predictive models etc.) that you can generate signals for. Built-in support for US equities (massive.com / IBKR), crypto (Hyperliquid, Aster, Lighter, plus CCXT via proxy), and Polymarket.
- In theory able to generate any signal using either built-in market data support (expandable to all exchanges/markets trivially), or if you need alternative data, you can bring that in via [`CustomSeriesModule`](https://engine.keronis.ai/data-and-alt-data/)
- This project does not ship with any kind of model training architecture. You need to train the models and find the signals yourself, but this project can trade the signals for you in a safe and performant way.
- For market data two ways of generating features work: either the usual bar based sampling (time, dollar, trade count etc.), or for very high performance strategies, like [Polymarket 5m digitals](src/cpp/packages/strategies/polymarket_digital/polymarket_digital.cpp), you can use the state machine feature generation (O(1) features from raw ticks).
- For offline model training make your agent investigate the bar based or state machine based approach, find what is better for your strategy (prompt via your favourite harness), generate the dataset offline either via the bar dataset generator (`create_bars`) or state machine feature generator (`historical_feature_gen`, where each msg is run through the state machine). You can join alternative data into the dataset offline, and join that at inference time via [`CustomSeriesModule`](https://engine.keronis.ai/data-and-alt-data/) for real-time serving.
- You can ensure train-serve parity via `backtest_runner`, and subsequently in live trading by running paper trading before running real money trading

## Core Modules

### Trading Core ([docs](https://engine.keronis.ai/core-primitives/) · [strategies](https://engine.keronis.ai/strategies/))
- **[`Core::Engine`](src/cpp/packages/trading_engine/include/market_making/engine.h)** — Central singleton orchestrating strategies, market events, order/fill/cancel acks, inventory, risk, and snapshots.
- **[`Core::Strategy`](src/cpp/packages/trading_engine/include/market_making/strategy.h) & [`StrategyRegistry`](src/cpp/packages/trading_engine/include/market_making/strategy_registry.h)** — Holds strategy config, per-symbol tickers, bound callbacks, and out-of-tree plugin registration (`KERONIS_REGISTER_STRATEGY`, `-DKERONIS_STRATEGY_DIRS`).
- **[`Core::TradeTicker`](src/cpp/packages/trading_engine/include/market_making/ticker.h)** — Per-symbol trading state managing active orders/trades, lock-free `AtomicSignal`, rate limits, and prediction-market outcome books.
- **[`Core::OrderBook`](src/cpp/packages/trading_engine/include/market_making/dtypes/orderbook.h) & [`RingBufferBook`](src/cpp/packages/trading_engine/include/market_making/dtypes/ring_buffer_book.h)** — Tick-indexed flat-array L2 order book with seqlock BBA fast path and O(1) updates.
- **[`Core::RiskEngine`](src/cpp/packages/trading_engine/include/market_making/dtypes/risk_engine.h)** — Pre-trade exposure and notional governor across global, account, and symbol levels.

### Market Data & Bars ([docs](https://engine.keronis.ai/data-and-alt-data/))
- **[`MarketDataStreams`](src/cpp/packages/market_data/include/market_data/market_data_streams.h) & [`MarketDataStreamManager`](src/cpp/packages/market_data/include/market_data/market_data_stream_manager.h)** — WebSocket feed manager, zero-allocation BBA pipeline, and declarative live coverage reloads (`MarketDataCoverage`).
- **[`BarAggregator`](src/cpp/packages/market_data/include/market_data/bar_aggregator.h) & [`OhlcvDataset`](src/cpp/packages/market_data/include/market_data/ohlcv_dataset.h)** (CLI: [`create_bars`](src/cpp/packages/market_data/tools/create_bars.cpp)) — Aggregates raw trade ticks (`$DATA_DIR_ROOT/raw/trades/`) into time, dollar-volume, or tick-count bars (`$DATA_DIR_ROOT/derived/bars/`) both live and offline, with lookahead-safe Parquet reads.
- **[`MarketData::HistoricalReader`](src/cpp/packages/market_data/include/market_data/historical_reader.h)** — Unified historical loader auto-detecting Parquet/SQLite under `$DATA_DIR_ROOT` for trades, OHLCV, Tardis L2/BBA, Polymarket trades, and funding.
- **[`DataRecorder`](src/cpp/packages/market_data/include/market_data/data_recorder.h)** — Lock-free writer persisting raw WebSocket stream frames and deduplicated strategy events to local disk.

### Features, ML Inference & Alternative Data ([state machines](https://engine.keronis.ai/state-machines/) · [alt-data](https://engine.keronis.ai/data-and-alt-data/))
- **[`StrategyStateMachine`](src/cpp/packages/market_data/include/market_data/strategy_state_machine.h), [`StateMachineDispatcher`](src/cpp/packages/market_data/include/market_data/state_machine_dispatcher.h) & [`StateMachineSyncer`](src/cpp/packages/market_data/include/market_data/sm_syncer.h)** — Stateful O(1) tick-level feature machines fanned out lock-free in live trading, checkpointed to local disk with REST catch-up on cold start, and replayed identically offline (`KERONIS_REGISTER_STATE_MACHINE`).
- **[`historical_feature_gen`](src/cpp/packages/historical_feature_gen/src/main.cpp)** — CLI binary replaying registered state machines over historical Parquet streams (`MergeIterator`) with incremental state resume to build ML training sets.
- **[`OnnxModel`](src/cpp/packages/common/include/onnx_model.h)** — Thread-safe in-process ONNX Runtime session wrapper for low-latency C++ inference.
- **[`AltDataManager`](src/cpp/packages/market_data/include/market_data/alt_data_manager.h) & [`CustomSeriesModule`](src/cpp/packages/market_data/include/market_data/custom_series_module.h)** — Lock-free point-in-time (`as_of_ms`) alt-data snapshots under `$DATA_DIR_ROOT/alt/`: built-in SEC filings/XBRL (`SecStore`), stock splits, Binance funding/L-S/status, plus bring-your-own JSON/JSONL series (`KERONIS_REGISTER_ALT_DATA`).

### Backtesting & Paper Trading ([quickstart](https://engine.keronis.ai/quickstart/) · [live & paper](https://engine.keronis.ai/live-and-paper/))
- **[`backtest_runner`](src/cpp/packages/backtest_runner/src/main.cpp) & [`Core::BacktestState`](src/cpp/packages/trading_engine/include/market_making/backtest_state.h)** — Offline Parquet replay through the exact same strategy callbacks with resting-book fill and cancel-latency simulation (plus [`export_strategy_config`](src/cpp/packages/live_infra/tools/export_strategy_config.cpp) to export live Postgres rows into `config.json`).
- **[`Live::PaperExchange`](src/cpp/packages/live_infra/include/live_infra/paper_exchange.h)** — Simulated live venue matching aggressor and resting maker orders against real-time depth and trade ranges before deploying real capital.

### Live Runtime, Venues & Ops ([live & paper](https://engine.keronis.ai/live-and-paper/) · [venues](https://engine.keronis.ai/custom-venues/) · [control server](https://engine.keronis.ai/control-server/))
- **[`Live::StateUpdater`](src/cpp/packages/live_infra/include/live_infra/state_updater.h)** — Main live trade loop, order routing, atomic local-disk state persistence/recovery (`TradingState`), SQLite standby handoff, and liveness heartbeats.
- **[`Live::AccountStreamManager`](src/cpp/packages/live_infra/include/live_infra/account_stream_manager.h)** — Direct per-account private WebSocket streams with listen-key refresh, staleness watchdogs, and normalized order-update dispatch.
- **Live Control Plane ([`EngineSignal`](src/cpp/packages/trading_engine/include/market_making/dtypes/engine_signal.h), [`StrategyCommandInbox`](src/cpp/packages/trading_engine/include/market_making/strategy_commands.h), [`QuoteHolds`](src/cpp/packages/live_infra/include/live_infra/quote_holds.h))** — Postgres-backed, acknowledged runtime instructions (`pull_quotes`, `remove_trade`, `stop_making_markets`, `alt_data_changed`, and crash-resumable strategy commands).
- **Native C++ Venue Clients** — [`PolymarketClient`](src/cpp/packages/common/include/trading/polymarket_client.h) (EIP-712 bulk signing), [`HyperliquidClient`](src/cpp/packages/common/include/trading/hyperliquid_client.h) (+ Rust [`hyperliquid_signer`](src/rust/hyperliquid_signer/src/lib.rs)), and [`AsterClient`](src/cpp/packages/common/include/trading/aster_client.h).
- **[`cpp_live_proxy`](src/py/cpp_live_proxy/cpp_live_proxy/main.py)** — Bundled Python FastAPI proxy for CCXT crypto exchanges, IBKR equities, user-data WebSockets, and Polymarket collateral rebalancing.
- **[`EngineControl::Server`](src/cpp/packages/engine_control_server/include/engine_control_server/server.h)** — Embedded localhost HTTP server for inspecting live orders, inventory, and books, plus gated control endpoints.
- **[`deploy/` Postgres Schema & Bootstrap](deploy/schema.sql)** — Relational schema and paper-trading seed templates for strategy configs, audit logs, and control-plane tables.

> **Why local disk persistence for live state?** Active orders, trades, feature state-machine checkpoints, and restart handoff locks live on local disk rather than an external database. That minimizes hard dependencies on external services that can go down (such as a remote PostgreSQL server) and makes horizontal sharding trivial—each live box owns its own state internally. See [Architecture](https://engine.keronis.ai/architecture/) for the full storage and restart-recovery breakdown.

## Documentation

Full documentation lives at **[engine.keronis.ai](https://engine.keronis.ai/)**:

- [Quickstart](https://engine.keronis.ai/quickstart/) — build, run tests, and run the example backtest
- [Architecture](https://engine.keronis.ai/architecture/) — system overview and tick-to-order dataflow
- [Core Primitives & Invariants](https://engine.keronis.ai/core-primitives/) — ownership, threading, and locking contracts
- [Strategies](https://engine.keronis.ai/strategies/) — writing out-of-tree C++20 strategies without forking
- [State Machines & ONNX](https://engine.keronis.ai/state-machines/) — `O(1)` tick features and in-process ONNX inference
- [Data, Alt-Data & Historical Modeling](https://engine.keronis.ai/data-and-alt-data/) — OHLCV bars (`create_bars`), SEC/splits/funding, and `CustomSeriesModule`
- [Live & Paper Trading](https://engine.keronis.ai/live-and-paper/) · [Custom Venues](https://engine.keronis.ai/custom-venues/) · [Control Server API](https://engine.keronis.ai/control-server/)
- Agent / LLM-friendly Markdown: **[llms.txt](https://engine.keronis.ai/llms.txt)** · **[llms-full.txt](https://engine.keronis.ai/llms-full.txt)**

## Build and Test

```bash
export VCPKG_ROOT=/path/to/vcpkg
make build     # Compile all C++/Rust binaries (pass -DKERONIS_ENABLE_GUI=OFF for headless)
make test      # Run 274 offline Catch2 unit tests
make backtest  # Offline synthetic cascade-buyer ONNX backtest
```

## Dependencies

- **Build (Linux):** CMake >= 3.24, C++20 compiler (GCC 13+ or Clang 17+), Ninja, [vcpkg](https://github.com/microsoft/vcpkg) (`VCPKG_ROOT` or `./vcpkg`), Rust >= 1.78 via `rustup` (`cargo` for `hyperliquid_signer`), and Python 3 + `pyarrow` for the example backtest data generator. ONNX Runtime is fetched automatically by `make build`.
- **Runtime — offline (`backtest_runner`, `create_bars`, `historical_feature_gen`):** local `DATA_DIR_ROOT` directory only (no database, NATS, or proxy required).
- **Runtime — live & paper (`live_infra`, `export_strategy_config`):** PostgreSQL (`DB_HOST`/`DB_PORT`/`DB_NAME`/`DB_USER`/`DB_PASSWORD` for `live_infra`; `DB_CONNECTION_STR` for [`./deploy/migrate.sh`](deploy/migrate.sh) and `export_strategy_config`), local disk for `DATA_DIR_ROOT` + `TradingState` recovery, and [`cpp_live_proxy`](src/py/cpp_live_proxy) (Python 3.12, for venue symbol metadata on startup and CCXT/IBKR execution; Polymarket, Hyperliquid, and Aster order signing runs natively in C++). Optional: NATS (`ENABLE_NATS_PUBLISHER=0` disables it).

## Contact

For direct inquiries: [neuvonenjarno@gmail.com](mailto:neuvonenjarno@gmail.com). For bug reports or technical questions, open an issue on [GitHub](https://github.com/JNeuvonen/keronisengine/issues).

## License

Apache-2.0 — see [LICENSE](LICENSE) and [NOTICE](NOTICE). MPFR and GMP are LGPL and linked as shared libraries. Provided as-is with no warranty; automated trading carries risk of financial loss.
