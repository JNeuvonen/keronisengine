BUILD_DIR ?= build
BUILD_TYPE ?= Release
JOBS ?= $(shell nproc 2>/dev/null || echo 4)
OFFLINE_LIVE_TAGS := "[paper_exchange],[paper_trading],[quote_holds],[normalized_trade],[lighter_market_data],[ohlcv],[state_machines],[custom_alt_data],[offline_bar_generator]"

.PHONY: help configure build test backtest cascade-backtest clean

help:
	@echo "Targets:"
	@echo "  make build             Configure (if needed) and compile all C++/Rust binaries"
	@echo "  make test              Build and run trading_engine_tests + offline live_infra_tests"
	@echo "  make backtest          Build and run the example sma_crossover backtest"
	@echo "  make cascade-backtest  Train the ONNX cascade-buyer model and run its backtest"
	@echo "  make clean             Remove $(BUILD_DIR)/"

configure:
	@CACHED_STRAT="$$(grep -E '^KERONIS_STRATEGY_DIRS:' "$(BUILD_DIR)/CMakeCache.txt" 2>/dev/null | cut -d= -f2- || true)"; \
	if [ ! -f "$(BUILD_DIR)/CMakeCache.txt" ] || [ -n "$(KERONIS_STRATEGY_DIRS)" -a "$$CACHED_STRAT" != "$(KERONIS_STRATEGY_DIRS)" ]; then \
		ORT="$${ONNXRUNTIME_ROOT:-$$(./scripts/fetch_onnxruntime.sh)}"; \
		GEN=""; command -v ninja >/dev/null 2>&1 && GEN="-G Ninja"; \
		TC=""; \
		if [ -n "$$VCPKG_ROOT" ] && [ -f "$$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" ]; then \
			TC="-DCMAKE_TOOLCHAIN_FILE=$$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake"; \
		elif [ -f "./vcpkg/scripts/buildsystems/vcpkg.cmake" ]; then \
			TC="-DCMAKE_TOOLCHAIN_FILE=$$(pwd)/vcpkg/scripts/buildsystems/vcpkg.cmake"; \
		fi; \
		STRAT=""; \
		[ -n "$(KERONIS_STRATEGY_DIRS)" ] && STRAT="-DKERONIS_STRATEGY_DIRS=$(KERONIS_STRATEGY_DIRS)"; \
		cmake -S . -B "$(BUILD_DIR)" $$GEN -DCMAKE_BUILD_TYPE="$(BUILD_TYPE)" $$TC -DONNXRUNTIME_ROOT="$$ORT" $$STRAT; \
	fi

build: configure
	cmake --build "$(BUILD_DIR)" -j"$(JOBS)"

test: build
	./$(BUILD_DIR)/bin/trading_engine_tests
	./$(BUILD_DIR)/bin/live_infra_tests $(OFFLINE_LIVE_TAGS)

backtest: build
	@PY="$${PYTHON:-$$( [ -x .venv/bin/python ] && echo .venv/bin/python || echo python3 )}"; \
	if ! "$$PY" -c "import pyarrow" >/dev/null 2>&1; then \
		echo "Error: pyarrow is required for the quickstart data generator (using $$PY)." >&2; \
		echo "Run: python3 -m venv .venv && .venv/bin/pip install pyarrow" >&2; \
		exit 1; \
	fi; \
	PYTHON="$$PY" ./examples/quickstart_backtest/run.sh ./$(BUILD_DIR)/bin/backtest_runner

cascade-backtest: build
	@PY="$${PYTHON:-$$( [ -x .venv/bin/python ] && echo .venv/bin/python || echo python3 )}"; \
	if ! "$$PY" -c "import numpy, pyarrow" >/dev/null 2>&1; then \
		echo "Error: numpy and pyarrow are required for the cascade-buyer example (using $$PY)." >&2; \
		echo "Run: python3 -m venv .venv && .venv/bin/pip install numpy pyarrow" >&2; \
		exit 1; \
	fi; \
	PYTHON="$$PY" ./examples/binance_liquidation_cascade_buyer/run.sh ./$(BUILD_DIR)/bin/backtest_runner

clean:
	rm -rf "$(BUILD_DIR)"
