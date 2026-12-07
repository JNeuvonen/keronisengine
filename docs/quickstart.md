# Quickstart

## Native build (Linux)

### Build dependencies

- Linux (Ubuntu 24.04 tested in CI), CMake >= 3.24, C++20 compiler (GCC 13+ or Clang 17+)
- Build tools:
  ```bash
  sudo apt-get update && sudo apt-get install -y \
    build-essential cmake git curl zip unzip tar ninja-build \
    autoconf autoconf-archive automake libtool pkg-config bison flex python3-venv \
    libgl1-mesa-dev libx11-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev
  ```
  *(Headless builds can omit the X11/OpenGL packages and pass `-DKERONIS_ENABLE_GUI=OFF` to CMake.)*
- [vcpkg](https://github.com/microsoft/vcpkg) bootstrapped locally:
  ```bash
  git clone https://github.com/microsoft/vcpkg "$HOME/vcpkg"
  "$HOME/vcpkg/bootstrap-vcpkg.sh" -disableMetrics
  export VCPKG_ROOT="$HOME/vcpkg"
  ```
- Rust toolchain >= 1.78 (`cargo`, via [rustup](https://rustup.rs/)) for the Hyperliquid order signer crate (`src/rust/hyperliquid_signer`). Note: Ubuntu 24.04's `apt install cargo` ships Rust 1.75, which cannot parse `Cargo.lock` v4 — install via `rustup`:
  ```bash
  curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh -s -- -y
  source "$HOME/.cargo/env"
  ```
- Python 3 with `pyarrow` in a virtualenv (used by `examples/quickstart_backtest/generate_sample_data.py`)

### Runtime dependencies

| Mode / Binaries | Required | Optional |
|---|---|---|
| **Offline** (`backtest_runner`, `create_bars`, `historical_feature_gen`) | Local `DATA_DIR_ROOT` directory (Parquet/SQLite datasets) | None — no PostgreSQL, NATS, or proxy needed |
| **Live & Paper** (`live_infra`, `export_strategy_config`) | **PostgreSQL** (`DB_HOST`/`DB_PORT`/`DB_NAME`/`DB_USER`/`DB_PASSWORD` for `live_infra`; `DB_CONNECTION_STR` for `./deploy/migrate.sh` and `export_strategy_config`), local disk for `DATA_DIR_ROOT` & `TradingState` recovery, and **`cpp_live_proxy`** (venue symbol metadata / CCXT & IBKR execution; set `CCXT_PROXY_BASE_URL`) | **NATS** (`ENABLE_NATS_PUBLISHER=0` disables it) |

### Compile & test

With `VCPKG_ROOT` exported (or system dependencies installed), `make test` fetches ONNX Runtime, configures CMake/Ninja, compiles all seven binaries, and runs the unit tests:

```bash
export VCPKG_ROOT=/path/to/vcpkg
make test
```

Or invoke CMake directly:

```bash
export VCPKG_ROOT=/path/to/vcpkg
ORT=$(./scripts/fetch_onnxruntime.sh)

cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" \
  -DONNXRUNTIME_ROOT="$ORT"

cmake --build build -j"$(nproc)"
```

This builds seven binaries under `build/bin/`:

| Binary | Purpose |
|---|---|
| `backtest_runner` | Event-driven historical replay from a JSON config |
| `live_infra` | Live and paper trading runtime |
| `historical_feature_gen` | Offline state-machine feature generator |
| `create_bars` | Offline bar generator (time, dollar-volume, or tick-count Parquet bars) |
| `export_strategy_config` | Export a live PostgreSQL strategy row to backtest `config.json` |
| `trading_engine_tests` | Core engine Catch2 unit tests |
| `live_infra_tests` | Live infra, `PaperExchange`, `QuoteHolds`, and market-data tests |

### Run tests

```bash
# Run both suites via Makefile
make test

# Or invoke the binaries directly:
# Core trading engine suite (225 test cases)
./build/bin/trading_engine_tests

# Offline live_infra unit tests (49 test cases)
./build/bin/live_infra_tests "[paper_exchange],[paper_trading],[quote_holds],[normalized_trade],[lighter_market_data],[ohlcv],[state_machines],[custom_alt_data],[offline_bar_generator]"
```

Why the tag filter on `live_infra_tests`? The unfiltered binary also contains live-network and exchange-testnet integration tests that require API keys and live WebSocket connections.

### Run the example backtest

`examples/quickstart_backtest/run.sh` generates 6 hours of synthetic 1-minute `BTCUSDT` Parquet bars and runs `sma_crossover` through `backtest_runner`:

```bash
python3 -m venv .venv
.venv/bin/pip install pyarrow
PYTHON=.venv/bin/python ./examples/quickstart_backtest/run.sh ./build/bin/backtest_runner
```

Output includes periodic NAV/PnL lines and dumps `summary.json`, `trades.json`, and `equity_curve.json`:

```text
[BACKTEST 2026-01-01 05:59:59.999UTC] NAV: 100087 | PnL: +82.5 | Fees: 2.1 | MaxDD: 0.00% | Trades: 5 (W:5 L:0 100%) | ...
[backtest_runner] dumped 5 trades to .../results/trades.json
[backtest_runner] dumped summary to .../results/summary.json
[backtest_runner] dumped equity curve to .../results/equity_curve.json
```

### Run the end-to-end ONNX example (`binance_liquidation_cascade_buyer`)

`examples/binance_liquidation_cascade_buyer/` pairs a retired early production strategy ([`binance_liquidation_cascade_buyer.cpp`](https://github.com/JNeuvonen/keronisengine/blob/main/src/cpp/packages/strategies/binance_liquidation_cascade_buyer/binance_liquidation_cascade_buyer.cpp)) with pretrained ONNX weights hosted on GitHub Releases (`example-models-v1`, training cutoff: start of 2024, auto-downloaded and SHA-256 verified) plus a zero-extra-dependency trainer (`train.py`, requiring only `numpy` + `pyarrow`):

```bash
.venv/bin/pip install numpy pyarrow
make cascade-backtest

# Replay the retired prod ONNX weights out-of-sample from 2024 forwards on real
# public Binance Vision 15m klines (XRPUSDT, SOLUSDT; no API key).
# Opens the native ImGui/GLFW dashboard when a display is present (pass --no-gui for headless, --train to fit your own):
PYTHON=.venv/bin/python ./examples/binance_liquidation_cascade_buyer/run.sh --binance
```

!!! warning "Educational reference only"
    `binance_liquidation_cascade_buyer` is an early retired production strategy open-sourced to show multi-horizon `OhlcvDataset` features, in-process ONNX inference, conviction-scaled sizing ramps, order expiry, and hold-duration exits. Historical edges decay—do not deploy it with real capital without your own research and out-of-sample validation.

### Bootstrap PostgreSQL (for `live_infra`)

Offline binaries need no database. To run `live_infra` (paper or live), create a PostgreSQL database and apply the baseline schema and any forward migrations with [`deploy/migrate.sh`](https://github.com/JNeuvonen/keronisengine/blob/main/deploy/migrate.sh):

```bash
createdb keronis
export DB_CONNECTION_STR="postgresql://localhost:5432/keronis"
./deploy/migrate.sh

# Optional: seed an example paper strategy
psql "$DB_CONNECTION_STR" -f deploy/seed_paper_strategy.sql
```

See [Live & Paper Trading](live-and-paper.md) for the full `live_infra` + `cpp_live_proxy` setup.
