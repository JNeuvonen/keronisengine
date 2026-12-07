# Documentation

KeronisEngine is an open-source C++20 systematic trading stack for US equities, crypto, and prediction markets. You bring the alpha and train your own models; KeronisEngine handles everything from offline bar/feature dataset generation and backtesting to live paper trading, in-process ONNX inference, risk checks, and venue execution using the same C++ strategy code end to end.

For a visual breakdown of module boundaries, threading, and memory layout, see [Architecture](architecture.md).

## Try It

Run [`binance_liquidation_cascade_buyer`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/strategies/binance_liquidation_cascade_buyer/binance_liquidation_cascade_buyer.cpp) — a retired strategy that ran in production with perfect train–serve parity — on 2024+ Binance data:

```bash
git clone https://github.com/JNeuvonen/keronisengine && cd keronisengine
export VCPKG_ROOT=/path/to/vcpkg && make build
python3 -m venv .venv && .venv/bin/pip install numpy pyarrow
./examples/binance_liquidation_cascade_buyer/run.sh --binance
```

No API keys needed — pulls the ONNX weights and public Binance klines automatically and opens the live GUI (`--no-gui` for headless). Prerequisites: [Quickstart](quickstart.md).

!!! warning "Not live alpha"
    This is not alpha that you should trade yourself—it is a retired strategy included purely as a realistic example you can get up and running quickly on historical data.

![KeronisEngine backtest dashboard](/assets/dashboard.png)

## Guides & Reference

### Getting Started

| Page | Covers |
|---|---|
| [Quickstart](quickstart.md) | Native Linux CMake/vcpkg build (`make test`), unit tests, and the end-to-end `binance_liquidation_cascade_buyer` ONNX backtest (with live ImGui/GLFW dashboard). |
| [Dependencies](dependencies.md) | Build dependencies, runtime dependencies by mode, PostgreSQL `deploy/migrate.sh`, and optional `cpp_live_proxy`. |
| [Comparison](comparison.md) | Architectural tradeoffs relative to NautilusTrader and HftBacktest. |
| [FAQ](faq.md) | Direct Q&A on design choices, ONNX inference, hardware, venues, and live operations. |

### Core Concepts

| Page | Covers |
|---|---|
| [Architecture](architecture.md) | Layer separation, `live_infra` topology, standby handoff, offline Parquet pipeline, and `RingBufferBook` internals. |
| [Core Primitives & Invariants](core-primitives.md) | Ownership, locking contracts, and sharp edges of `OhlcvDataset`, `MarketDataStreams`, `Core::Engine`, `TradeTicker`, `StateUpdater`, `PaperExchange`, and `QuoteHolds`. |
| [Strategies](strategies.md) | Walkthroughs of `binance_liquidation_cascade_buyer`, `polymarket_digital`, `binance_onnx_perp`, and `cross_venue_arb`, locking rules, and out-of-tree builds (`-DKERONIS_STRATEGY_DIRS`). |
| [State Machines & ONNX](state-machines.md) | Writing streaming C++ `StrategyStateMachine` classes, warmup guards, live reconnect catch-up, and `OnnxModel::predict()`. |
| [Data, Alt-Data & Historical Modeling](data-and-alt-data.md) | `OhlcvDataset`, offline `create_bars` (time/dollar/tick), point-in-time SEC EDGAR filings & XBRL facts, stock splits, Binance funding/L-S series, `CustomSeriesModule`, and `HistoricalReader`. |
| [Custom Venues & Feeds](custom-venues.md) | Adding CCXT/proxy adapters, `MarketDataStreams` feeds, native execution clients, and multi-outcome event markets. |

### Operations & Reference

| Page | Covers |
|---|---|
| [Live & Paper Trading](live-and-paper.md) | Local PostgreSQL + NATS + `cpp_live_proxy` setup, `PaperExchange` fill model, durable `QuoteHolds`, and venue configuration. |
| [Control Server API](control-server.md) | Embedded localhost HTTP endpoints (`/control/engine/*`), health checks, and gated controls. |
| [Configuration](configuration.md) | Environment variables for `live_infra` and `export_strategy_config`, plus backtest `config.json` schema. |

## End-to-end workflow

1. **Offline dataset & feature generation (`create_bars` / `historical_feature_gen`):** Build time, dollar-volume, or tick-count OHLCV bars from raw trades with `create_bars`, or replay raw tick streams through a compiled `O(1)` `StrategyStateMachine` via `historical_feature_gen`. Join external alternative data offline and serve it point-in-time at inference via `CustomSeriesModule`. Train your models in whatever stack you prefer (LightGBM, XGBoost, PyTorch, etc.) and export to `.onnx`.
2. **Historical backtest (`backtest_runner`):** Replay Parquet bars, trades, order books, and precomputed `market_data.predictions` through the exact same C++ strategy callbacks with configurable latency, fees, leverage, and Polymarket queue-notional fills. Emits `summary.json`, `trades.json`, and `equity_curve.json`.
3. **Paper and live execution (`live_infra`):** Run the same compiled `StrategyStateMachine`, `CustomSeriesModule` alt-data, and `.onnx` model against live feeds with `PaperExchange` before connecting live accounts with risk caps, durable `QuoteHolds`, and HTTP introspection.

## Supported venues & adapters

| Venue | Market data | Execution | Notes |
|---|---|---|---|
| **Polymarket** | Native CLOB WS | Native (EIP-712 bulk) | Multi-outcome tickers, tick-size events, queue-notional backtesting |
| **Hyperliquid** | Native WS | Native (Rust signer) | Mainnet and testnet (`HYPERLIQUID_USE_TESTNET=1`) |
| **Aster** | Native WS | Native | Mainnet and testnet (`ASTER_USE_TESTNET=1`) |
| **Lighter** | Native REST + L2 WS | `PaperExchange` | Nonce-checked `LighterOrderBook` and `DepthHistory` |
| **Binance / Bybit / OKX / Gate.io / Bitget** | Native WS / Parquet | Bundled `cpp_live_proxy` | CCXT execution and user-data WebSockets (`src/py/cpp_live_proxy`) |
| **Coinbase** | Parquet / external | Bundled `cpp_live_proxy` | CCXT execution via `cpp_live_proxy` |
| **US Equities (Polygon.io / Massive.com + IBKR)** | Polygon.io / Parquet | Bundled `cpp_live_proxy` | Interactive Brokers Gateway and active-plus-delisted US equity catalog (`POLYGON_API_KEY`) |
| **Custom venues & alt-data** | Modular streams / `CustomSeriesModule` | Modular ticker & proxy | Point-in-time JSON/JSONL series (`CustomSeriesModule`), `KERONIS_REGISTER_ALT_DATA`, and extensible venue adapters |

## Included in the repository

- **Platform:** Linux, C++20 (engine), Rust (Hyperliquid signer), Python 3.12 (bundled `cpp_live_proxy`).
- **Binaries & tests:** `live_infra`, `backtest_runner`, `historical_feature_gen`, `create_bars`, `export_strategy_config`, 270+ Catch2 unit tests, 2 streaming feature templates (`windowed_taker_flow`, `spread`), reference strategies (`binance_liquidation_cascade_buyer`, `polymarket_digital`, `binance_onnx_perp`, `cross_venue_arb`, `discretionary`), and `deploy/` SQL schema & config templates.
- **Machine-readable docs:** [`/llms.txt`](https://engine.keronis.ai/llms.txt) and [`/llms-full.txt`](https://engine.keronis.ai/llms-full.txt).

## Dependencies

- **Build (Linux):** CMake >= 3.24, C++20 compiler (GCC 13+ or Clang 17+), Ninja, [vcpkg](https://github.com/microsoft/vcpkg), Rust >= 1.78 via `rustup` (`cargo` for `hyperliquid_signer`), and Python 3 + `numpy`/`pyarrow` for the example backtests. ONNX Runtime is fetched automatically by `make build`.
- **Runtime — offline (`backtest_runner`, `create_bars`, `historical_feature_gen`):** local `DATA_DIR_ROOT` directory only (no database, NATS, or proxy required).
- **Runtime — live & paper (`live_infra`, `export_strategy_config`):** PostgreSQL (`DB_HOST`/`DB_PORT`/`DB_NAME`/`DB_USER`/`DB_PASSWORD` for `live_infra`; `DB_CONNECTION_STR` for [`./deploy/migrate.sh`](https://github.com/JNeuvonen/keronisengine/blob/main/deploy/migrate.sh) and `export_strategy_config`), local disk for `DATA_DIR_ROOT` + `TradingState` recovery, and `cpp_live_proxy` (Python 3.12, for venue symbol metadata on startup and CCXT/IBKR execution; Polymarket, Hyperliquid, and Aster order signing runs natively in C++). Optional: NATS (`ENABLE_NATS_PUBLISHER=0` disables it).

## Contact

For direct inquiries: [neuvonenjarno@gmail.com](mailto:neuvonenjarno@gmail.com). For bug reports or technical questions, open an issue on [GitHub](https://github.com/JNeuvonen/keronisengine/issues).

!!! warning "Disclaimer"
    Apache-2.0 licensed, provided as-is without warranty. Validate strategies in `backtest_runner` and `PaperExchange` before connecting live capital.
