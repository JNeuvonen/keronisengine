# Dependencies

KeronisEngine keeps build and runtime dependencies minimal and explicit. Offline binaries (`backtest_runner`, `create_bars`, `historical_feature_gen`) require no external services; only `live_infra` requires PostgreSQL.

## Build dependencies (Linux)

Tested on Ubuntu 24.04 in CI:

- **Compiler & build tools:** CMake >= 3.24, C++20 compiler (GCC 13+ or Clang 17+), Ninja, and autotools:
  ```bash
  sudo apt-get update && sudo apt-get install -y \
    build-essential cmake git curl zip unzip tar ninja-build \
    autoconf autoconf-archive automake libtool pkg-config bison flex python3-venv \
    libgl1-mesa-dev libx11-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev
  ```
  *(Pass `-DKERONIS_ENABLE_GUI=OFF` to CMake on headless servers to skip the native ImGui/GLFW dashboard and X11/OpenGL libraries.)*
- **C++ libraries via [vcpkg](https://github.com/microsoft/vcpkg):** defined in [`vcpkg.json`](https://github.com/JNeuvonen/keronisengine/blob/main/vcpkg.json) (Arrow/Parquet, OpenSSL, libcurl, libpq, SQLite3, nlohmann_json, simdjson, TBB, libsecp256k1, MPFR/GMP, ZeroMQ, NATS, libsodium, Catch2).
- **ONNX Runtime:** downloaded automatically into `third_party/onnxruntime` by `make build` via [`scripts/fetch_onnxruntime.sh`](https://github.com/JNeuvonen/keronisengine/blob/main/scripts/fetch_onnxruntime.sh).
- **Rust >= 1.78 (`cargo` via [rustup](https://rustup.rs/)):** builds the bundled Hyperliquid EIP-712 signer shared library ([`src/rust/hyperliquid_signer`](https://github.com/JNeuvonen/keronisengine/tree/main/src/rust/hyperliquid_signer)). Ubuntu 24.04's `apt install cargo` (1.75) is too old for `Cargo.lock` v4.
- **Python 3 + `numpy` + `pyarrow`:** only needed to run the example backtest in `examples/binance_liquidation_cascade_buyer/`.

## Runtime dependencies

| Mode / Binaries | Required | Optional |
|---|---|---|
| **Offline** (`backtest_runner`, `create_bars`, `historical_feature_gen`) | Local `DATA_DIR_ROOT` directory (Parquet/SQLite datasets) | None — zero external services |
| **Live & Paper** (`live_infra`, `export_strategy_config`) | **PostgreSQL** (`DB_HOST`/`DB_PORT`/`DB_NAME`/`DB_USER`/`DB_PASSWORD` for `live_infra`; `DB_CONNECTION_STR` for `deploy/migrate.sh` and `export_strategy_config`), local disk (`DATA_DIR_ROOT`, atomic `TradingState` snapshots, SQLite liveness/handoff), **`cpp_live_proxy`** (Python 3.12, serves venue symbol metadata on startup plus CCXT/IBKR execution) | **NATS** (`ENABLE_NATS_PUBLISHER=0` disables it) |

Order signing and submission for **Polymarket**, **Hyperliquid**, and **Aster** run natively in C++ inside `live_infra`, while `cpp_live_proxy` provides venue symbol metadata (`symbol_exchange_info`) on boot and order routing for CCXT exchanges and IBKR equities.

### PostgreSQL schema & migrations

Bootstrap a database with [`deploy/migrate.sh`](https://github.com/JNeuvonen/keronisengine/blob/main/deploy/migrate.sh), which applies the idempotent baseline [`deploy/schema.sql`](https://github.com/JNeuvonen/keronisengine/blob/main/deploy/schema.sql) (containing only the tables used by KeronisEngine) and any unapplied files in `deploy/migrations/*.sql`:

```bash
createdb keronis
export DB_CONNECTION_STR="postgresql://localhost:5432/keronis"
./deploy/migrate.sh

# Optional: seed an example paper strategy
psql "$DB_CONNECTION_STR" -f deploy/seed_paper_strategy.sql
```

### Python venue proxy (`cpp_live_proxy`, optional)

Only needed if you execute on CCXT exchanges (Binance, Bybit, OKX, Gate.io, Bitget, Coinbase) or US equities via IBKR:

```bash
python3 -m venv .venv-proxy
.venv-proxy/bin/pip install -r src/py/cpp_live_proxy/cpp_live_proxy/requirements.txt
.venv-proxy/bin/pip install --no-deps ./src/py/cpp_live_proxy
```

## Shared library & licensing notes

- **MPFR and GMP** are LGPL and are always linked dynamically as shared libraries (`libmpfr.so`, `libgmp.so`), never statically.
- **`libonnxruntime.so.1`** and **`libhyperliquid_signer.so`** are linked with build-tree `RUNPATH` so binaries under `build/bin/` run without setting `LD_LIBRARY_PATH`.
