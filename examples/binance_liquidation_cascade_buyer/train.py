#!/usr/bin/env python3
"""Train and export the ONNX model + dataset + config for binance_liquidation_cascade_buyer.

Uses only Python stdlib + numpy + pyarrow (no PyTorch / scikit-learn / onnx pip
package required). Supports both an instant offline synthetic liquidation-cascade
dataset (default) and real public Binance Vision 15m USD-M futures klines
(--binance, no API key required) across multiple symbols and date ranges.
"""

from __future__ import annotations

import argparse
import csv
import hashlib
import io
import json
import math
import os
import sys
import threading
import time
import urllib.error
import urllib.request
import zipfile
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timezone
from pathlib import Path
from typing import Dict, List, Tuple

import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq

LOOKBACKS = (1, 2, 4, 16, 48, 96, 288, 672)
INTERVAL_MS = 900_000  # 15m bars
HORIZON_BARS = 4       # 1h forward return target
RIDGE_ALPHA = 1e-2

PRETRAINED_MODEL_URL = (
    "https://github.com/JNeuvonen/keronisengine/releases/download/"
    "example-models-v1/binance_liquidation_cascade_buyer.onnx"
)
PRETRAINED_MODEL_SHA256 = (
    "aa842281f563f8a4601ef0602833afb80c4e30c31f0dee69c01e33b9e1746174"
)


# ---------------------------------------------------------------------------
# Minimal pure-Python ONNX (IR v7, opset 13) serializer for y = x @ W + b
# ---------------------------------------------------------------------------

def _varint(value: int) -> bytes:
    out = bytearray()
    while True:
        byte = value & 0x7F
        value >>= 7
        if value:
            out.append(byte | 0x80)
        else:
            out.append(byte)
            return bytes(out)


def _field_varint(field_no: int, value: int) -> bytes:
    return _varint((field_no << 3) | 0) + _varint(value)


def _field_bytes(field_no: int, payload: bytes) -> bytes:
    return _varint((field_no << 3) | 2) + _varint(len(payload)) + payload


def _field_str(field_no: int, text: str) -> bytes:
    return _field_bytes(field_no, text.encode("utf-8"))


def _tensor_proto(name: str, dims: Tuple[int, ...], values: np.ndarray) -> bytes:
    raw = np.asarray(values, dtype="<f4").tobytes()
    parts = [_field_varint(1, d) for d in dims]
    parts.append(_field_varint(2, 1))  # TensorProto.FLOAT = 1
    parts.append(_field_str(8, name))
    parts.append(_field_bytes(9, raw))
    return b"".join(parts)


def _value_info_proto(name: str, dims: Tuple[int, ...]) -> bytes:
    dim_msgs = b"".join(_field_bytes(1, _field_varint(1, d)) for d in dims)
    tensor_type = _field_varint(1, 1) + _field_bytes(2, dim_msgs)  # FLOAT + shape
    type_proto = _field_bytes(1, tensor_type)
    return _field_str(1, name) + _field_bytes(2, type_proto)


def _node_proto(op_type: str, inputs: List[str], outputs: List[str], name: str) -> bytes:
    parts = [_field_str(1, inp) for inp in inputs]
    parts.extend(_field_str(2, out) for out in outputs)
    parts.append(_field_str(3, name))
    parts.append(_field_str(4, op_type))
    return b"".join(parts)


def export_linear_onnx(path: Path, weights: np.ndarray, bias: float) -> None:
    """Write a valid ONNX (opset 13) model: Y[1,1] = X[1,8] @ W[8,1] + B[1]."""
    w = np.asarray(weights, dtype=np.float32).reshape(-1, 1)
    b = np.asarray([bias], dtype=np.float32)
    n_in = w.shape[0]

    graph = b"".join([
        _field_bytes(1, _node_proto("MatMul", ["X", "W"], ["XW"], "matmul_0")),
        _field_bytes(1, _node_proto("Add", ["XW", "B"], ["Y"], "add_0")),
        _field_str(2, "cascade_buyer_linear"),
        _field_bytes(5, _tensor_proto("W", (n_in, 1), w)),
        _field_bytes(5, _tensor_proto("B", (1,), b)),
        _field_bytes(11, _value_info_proto("X", (1, n_in))),
        _field_bytes(12, _value_info_proto("Y", (1, 1))),
    ])

    opset = _field_str(1, "") + _field_varint(2, 13)
    model = b"".join([
        _field_varint(1, 7),  # ir_version = 7
        _field_str(2, "keronisengine-example-trainer"),
        _field_bytes(7, graph),
        _field_bytes(8, opset),
    ])
    path.write_bytes(model)


# ---------------------------------------------------------------------------
# Data loading / generation
# ---------------------------------------------------------------------------

def month_range(start_ym: str, end_ym: str) -> List[str]:
    sy, sm = map(int, start_ym.split("-"))
    ey, em = map(int, end_ym.split("-"))
    months: List[str] = []
    y, m = sy, sm
    while (y, m) <= (ey, em):
        months.append(f"{y:04d}-{m:02d}")
        m += 1
        if m > 12:
            m = 1
            y += 1
    return months


def generate_synthetic_bars(symbol: str, num_bars: int = 1920, seed: int = 42) -> List[Dict[str, float]]:
    """Generate 20 days of synthetic 15m bars with periodic liquidation cascades."""
    rng = np.random.default_rng(seed)
    start_ms = 1767225600000  # 2026-01-01T00:00:00Z
    price = 150.0 if symbol.startswith("SOL") else 2.20
    rebound_queue = [0.0] * (num_bars + 16)
    bars: List[Dict[str, float]] = []

    for i in range(num_bars):
        t_open = start_ms + i * INTERVAL_MS
        t_close = t_open + INTERVAL_MS - 1
        ret = float(rng.normal(0.0, 0.0025)) + rebound_queue[i]

        # Inject a sharp liquidation flush roughly every ~48 bars (12h)
        if i >= 20 and i % 48 == 0:
            drop = -float(rng.uniform(0.03, 0.05))
            ret += drop
            fast_rebound = -drop * float(rng.uniform(0.55, 0.75))
            for k in range(1, 5):
                rebound_queue[i + k] += fast_rebound / 4.0
        else:
            ret += 0.00035

        o = price
        c = round(o * math.exp(ret), 4)
        wick = abs(c - o) * 0.35 + o * 0.001
        hi = round(max(o, c) + wick, 4)
        lo = round(min(o, c) - wick, 4)
        vol = round(5000.0 * (1.0 + 10.0 * abs(ret)), 2)
        qvol = round(vol * c, 2)
        bars.append({
            "kline_open_time_ms": t_open,
            "kline_close_time_ms": t_close,
            "open_price": o,
            "high_price": hi,
            "low_price": lo,
            "close_price": c,
            "volume": vol,
            "quote_asset_volume": qvol,
            "number_of_trades": int(1500 + 20000 * abs(ret)),
            "taker_buy_base_volume": round(vol * 0.48, 2),
            "taker_buy_quote_volume": round(qvol * 0.48, 2),
        })
        price = c
    return bars


def _cache_dir() -> Path:
    base = Path(os.environ.get("XDG_CACHE_HOME", Path.home() / ".cache"))
    d = base / "keronis_binance_vision"
    d.mkdir(parents=True, exist_ok=True)
    return d


def fetch_pretrained_model() -> Path:
    """Download and SHA-256-verify the pretrained retired-prod ONNX model (cached)."""
    cache_file = _cache_dir() / "binance_liquidation_cascade_buyer.onnx"
    if cache_file.is_file():
        digest = hashlib.sha256(cache_file.read_bytes()).hexdigest()
        if digest == PRETRAINED_MODEL_SHA256:
            return cache_file
    print(f"Downloading pretrained ONNX model from {PRETRAINED_MODEL_URL} ...")
    with urllib.request.urlopen(PRETRAINED_MODEL_URL, timeout=60) as resp:
        data = resp.read()
    digest = hashlib.sha256(data).hexdigest()
    if digest != PRETRAINED_MODEL_SHA256:
        raise RuntimeError(
            f"SHA-256 mismatch for pretrained model: expected {PRETRAINED_MODEL_SHA256}, got {digest}"
        )
    cache_file.write_bytes(data)
    return cache_file


def download_binance_vision_month(
    symbol: str,
    year_month: str,
    progress: Dict[str, object] | None = None,
) -> List[Dict[str, float]]:
    """Fetch free public 15m USD-M futures klines from data.binance.vision (cached, with retry)."""
    cache_file = _cache_dir() / f"{symbol}-15m-{year_month}.zip"
    if cache_file.is_file():
        raw_zip = cache_file.read_bytes()
        source_label = "cached"
    else:
        url = (
            f"https://data.binance.vision/data/futures/um/monthly/klines/"
            f"{symbol}/15m/{symbol}-15m-{year_month}.zip"
        )
        raw_zip = b""
        for attempt in range(4):
            try:
                with urllib.request.urlopen(url, timeout=60) as resp:
                    raw_zip = resp.read()
                break
            except (urllib.error.HTTPError, urllib.error.URLError, TimeoutError) as exc:
                retryable = not isinstance(exc, urllib.error.HTTPError) or exc.code in (429, 500, 502, 503, 504)
                if attempt == 3 or not retryable:
                    raise
                delay = 1.5 * (2 ** attempt)
                print(f"  [retry {attempt + 1}/3] {symbol} {year_month} after {exc}; sleeping {delay:.1f}s...", flush=True)
                time.sleep(delay)
        cache_file.write_bytes(raw_zip)
        source_label = f"downloaded {len(raw_zip) // 1024} KB"

    if progress is not None:
        with progress["lock"]:
            progress["done"] += 1
            done = progress["done"]
            total = progress["total"]
        print(f"  [{done:2d}/{total}] {symbol} {year_month} ({source_label})", flush=True)

    bars: List[Dict[str, float]] = []
    with zipfile.ZipFile(io.BytesIO(raw_zip)) as zf:
        csv_name = next(n for n in zf.namelist() if n.endswith(".csv"))
        with zf.open(csv_name) as f:
            reader = csv.reader(io.TextIOWrapper(f, encoding="utf-8"))
            for row in reader:
                if not row or not row[0].isdigit():
                    continue
                bars.append({
                    "kline_open_time_ms": int(row[0]),
                    "open_price": float(row[1]),
                    "high_price": float(row[2]),
                    "low_price": float(row[3]),
                    "close_price": float(row[4]),
                    "volume": float(row[5]),
                    "kline_close_time_ms": int(row[6]),
                    "quote_asset_volume": float(row[7]),
                    "number_of_trades": int(row[8]),
                    "taker_buy_base_volume": float(row[9]),
                    "taker_buy_quote_volume": float(row[10]),
                })
    return bars


def download_symbol_months(
    symbol: str,
    months: List[str],
    progress: Dict[str, object] | None = None,
) -> List[Dict[str, float]]:
    with ThreadPoolExecutor(max_workers=4) as pool:
        chunks = list(pool.map(lambda ym: download_binance_vision_month(symbol, ym, progress), months))
    bars: List[Dict[str, float]] = []
    for chunk in chunks:
        bars.extend(chunk)
    bars.sort(key=lambda b: b["kline_open_time_ms"])
    return bars


def write_parquet_bars(bar_dir: Path, bars: List[Dict[str, float]]) -> None:
    by_day: Dict[Tuple[int, int, int], List[Dict[str, float]]] = {}
    for b in bars:
        dt = datetime.fromtimestamp(b["kline_open_time_ms"] / 1000.0, tz=timezone.utc)
        by_day.setdefault((dt.year, dt.month, dt.day), []).append(b)

    for (y, m, d), day_bars in sorted(by_day.items()):
        part_dir = bar_dir / f"parquets/year={y:04d}/month={m:02d}/day={d:02d}"
        part_dir.mkdir(parents=True, exist_ok=True)
        table = pa.table({
            "kline_open_time_ms": pa.array([b["kline_open_time_ms"] for b in day_bars], type=pa.int64()),
            "kline_close_time_ms": pa.array([b["kline_close_time_ms"] for b in day_bars], type=pa.int64()),
            "open_price": pa.array([b["open_price"] for b in day_bars], type=pa.float64()),
            "high_price": pa.array([b["high_price"] for b in day_bars], type=pa.float64()),
            "low_price": pa.array([b["low_price"] for b in day_bars], type=pa.float64()),
            "close_price": pa.array([b["close_price"] for b in day_bars], type=pa.float64()),
            "volume": pa.array([b["volume"] for b in day_bars], type=pa.float64()),
            "quote_asset_volume": pa.array([b["quote_asset_volume"] for b in day_bars], type=pa.float64()),
            "number_of_trades": pa.array([b["number_of_trades"] for b in day_bars], type=pa.int64()),
            "taker_buy_base_volume": pa.array([b["taker_buy_base_volume"] for b in day_bars], type=pa.float64()),
            "taker_buy_quote_volume": pa.array([b["taker_buy_quote_volume"] for b in day_bars], type=pa.float64()),
        })
        pq.write_table(table, part_dir / f"{y:04d}-{m:02d}-{d:02d}.parquet")


# ---------------------------------------------------------------------------
# Feature computation (exact match to C++ TechnicalAnalysis::log_rocp) & Ridge
# ---------------------------------------------------------------------------

def build_features_and_targets(closes: np.ndarray) -> Tuple[np.ndarray, np.ndarray, np.ndarray]:
    max_lb = max(LOOKBACKS)
    n = len(closes) - HORIZON_BARS
    if n <= max_lb:
        raise ValueError(f"Need > {max_lb + HORIZON_BARS} bars, got {len(closes)}")

    idx = np.arange(max_lb, n)
    feats = np.column_stack([np.log(closes[idx] / closes[idx - p]) for p in LOOKBACKS])
    target = closes[idx + HORIZON_BARS] / closes[idx]  # gross forward return (~1.0)
    return idx, feats, target


def fit_ridge(x: np.ndarray, y: np.ndarray, alpha: float = RIDGE_ALPHA) -> Tuple[np.ndarray, float]:
    x_mean = x.mean(axis=0)
    y_mean = float(y.mean())
    xc = x - x_mean
    yc = y - y_mean
    a = xc.T @ xc + alpha * np.eye(x.shape[1])
    w = np.linalg.solve(a, xc.T @ yc)
    b = y_mean - float(x_mean @ w)
    return w, b


def write_backtest_config(
    out_dir: Path,
    symbol_dirs: List[Tuple[str, Path]],
    model_path: Path,
    sim_start_ms: int,
    sim_end_ms: int,
    show_gui: bool = False,
) -> Path:
    trade_tickers = []
    ohlcv_klines = []
    for idx, (symbol, bar_dir) in enumerate(symbol_dirs, start=1):
        base_asset = symbol[:-4] if symbol.endswith("USDT") else symbol
        trade_tickers.append({
            "id": idx,
            "symbol": symbol,
            "base_asset": base_asset,
            "quote_asset": "USDT",
            "is_active": True,
            "is_closed": False,
            "is_accepting_orders": True,
            "is_order_book_enabled": False,
            "is_neg_risk": False,
            "num_outcomes": 0,
            "order_min_size": 0.0,
            "order_price_min_tick_size": 0.0,
            "accepting_orders_timestamp_ms": 0,
            "event_start_time_ms": 0,
            "event_end_time_ms": 0,
            "condition_id": "",
            "slug": "",
            "outcome_names": [],
            "clob_token_ids": [],
        })
        ohlcv_klines.append({
            "path": str(bar_dir),
            "symbol": symbol,
            "exchange_name": "binance",
            "market_type": "swap",
        })

    config = {
        "strategies": [
            {
                "id": 1,
                "strategy_name": "binance_liquidation_cascade_buyer",
                "strategy_type": "crypto_swap",
                "main_exchange": "binance",
                "account_mode": "shared",
                "candle_interval_ms": INTERVAL_MS,
                "exchanges_list": [
                    {
                        "account_id": 1,
                        "exchange_name": "binance",
                        "market_type": "swap",
                    }
                ],
                "trade_tickers": trade_tickers,
                "models": [
                    {
                        "name": "CASCADE_BUYER",
                        "path_to_model": str(model_path),
                    }
                ],
                "model_schedule_path": "",
                "series_slug": "",
                "is_disabled": False,
                "is_in_reduce_only": False,
                "is_market_making_strategy": False,
                "is_paper_trading": False,
                "is_trading_on_prediction_market": False,
                "is_using_all_available_symbols": False,
                "is_using_nominal_max_position": False,
                "is_using_percentage_max_position": True,
                "allow_co_strategy_compounding": True,
                "discretionary_multi_account": False,
                "needs_to_run_realtime": True,
                "percentage_max_position": 20.0,
                "nominal_max_position": 0.0,
                "max_directional_exposure": 1.0,
                "max_sizing_per_symbol": 0.0,
                "num_max_orders_10_sec": 1000,
                "num_max_orders_1_min": 1000,
                "num_max_orders_1_hour": 10000,
            }
        ],
        "discretionary_accounts": [],
        "market_data": {
            "ohlcv_klines": ohlcv_klines,
            "trades": [],
            "aggr_trades": [],
            "order_book_snapshots": [],
            "order_book_updates": [],
            "predictions": [],
        },
        "simulation_start_date_ms": sim_start_ms,
        "simulation_end_date_ms": sim_end_ms,
        "market_data_reading_offset_ms": 700 * INTERVAL_MS,
        "fee_rate_coeff": 1.0,
        "swap_leverage": 5.0,
        "exchanges": [
            {
                "exchange_name": "binance",
                "market_type": "swap",
                "taker_fee_rate": 0.0005,
                "maker_fee_rate": 0.0002,
                "maker_rebate_rate": 0.0,
                "accounts": [
                    {
                        "account_id": 1,
                        "quote_assets": [
                            {
                                "asset": "USDT",
                                "initial_balance": 100000.0,
                                "price_multiplier": 1.0,
                            }
                        ],
                    }
                ],
            }
        ],
        "is_strategy_development": False,
        "emit_trading_logs": False,
        "ohlcv_delay_ms": 0,
        "skip_reading_data_with_offset_on_trades": True,
        "market_data_library_root_path": str(out_dir),
        "output_dir": str(out_dir / "results"),
        "autofill_orders": True,
        "num_required_klines_on_datasets": 700,
        "read_all_market_data_at_once": True,
        "skip_historical_order_accumulation_on_backtest": False,
        "run_strategy_on_bar_arrival": True,
        "latency_to_exchange": 0,
        "ack_cancels_at_exchange_removal": True,
        "use_trade_price_for_fills": False,
        "show_realtime_dashboard": show_gui,
        "aggregate_klines_from_trades": False,
        "generate_predictions_from_klines": True,
        "market_data_replay": {
            "load_mode": "eager",
            "chunk_duration_ms": 3600000,
        },
    }
    config_path = out_dir / "config.json"
    config_path.write_text(json.dumps(config, indent=2) + "\n")
    return config_path


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out_dir", type=Path, help="Working directory for model, Parquet bars, and config.json")
    parser.add_argument("--binance", action="store_true", help="Download real public Binance Vision 15m futures klines")
    parser.add_argument("--symbols", default="XRPUSDT,SOLUSDT", help="Comma-separated Binance USD-M symbols (default: XRPUSDT,SOLUSDT)")
    parser.add_argument("--train-start", default="2023-01", help="Training start YYYY-MM (with --binance)")
    parser.add_argument("--train-end", default="2023-12", help="Training end YYYY-MM (with --binance)")
    parser.add_argument("--test-start", default="2024-01", help="Out-of-sample test start YYYY-MM (with --binance)")
    parser.add_argument("--test-end", default="2026-11", help="Out-of-sample test end YYYY-MM (with --binance)")
    parser.add_argument("--model", type=Path, default=None, help="Use a local .onnx model instead of pretrained/trained")
    parser.add_argument("--train", action="store_true", help="Train a fresh Ridge ONNX model instead of using the pretrained release weights")
    gui_group = parser.add_mutually_exclusive_group()
    gui_group.add_argument("--gui", action="store_true", help="Force native ImGui/GLFW dashboard on")
    gui_group.add_argument("--no-gui", action="store_true", help="Run headless without the ImGui/GLFW dashboard")
    args = parser.parse_args()

    has_display = sys.platform == "darwin" or bool(os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY"))
    show_gui = True if args.gui else (False if args.no_gui else has_display)

    symbols = [s.strip().upper() for s in args.symbols.split(",") if s.strip()]
    out_dir = args.out_dir.resolve()
    model_path = out_dir / "model.onnx"
    out_dir.mkdir(parents=True, exist_ok=True)

    use_pretrained = args.binance and args.model is None and not args.train
    if use_pretrained:
        resolved_model = fetch_pretrained_model()
    elif args.model is not None:
        resolved_model = args.model.resolve()
        if not resolved_model.is_file():
            raise FileNotFoundError(f"Model not found: {resolved_model}")
    else:
        resolved_model = None

    train_feats_all, train_targets_all = [], []
    test_feats_all, test_targets_all = [], []
    symbol_dirs: List[Tuple[str, Path]] = []
    sim_start_ms = None
    sim_end_ms = None

    # When using an existing/pretrained model, only fetch the single month before test_start for 700-bar warmup
    if args.binance:
        if resolved_model is not None:
            ty, tm = map(int, args.test_start.split("-"))
            wy, wm = (ty - 1, 12) if tm == 1 else (ty, tm - 1)
            train_months = [f"{wy:04d}-{wm:02d}"]
        else:
            train_months = month_range(args.train_start, args.train_end)
        test_months = month_range(args.test_start, args.test_end)
        print(
            f"Fetching Binance Vision 15m klines for {','.join(symbols)} "
            f"(warmup/train {train_months[0]}..{train_months[-1]}, OOS {args.test_start}..{args.test_end}; "
            f"cache: {_cache_dir()})...",
            flush=True,
        )
        progress = {
            "lock": threading.Lock(),
            "done": 0,
            "total": len(symbols) * (len(train_months) + len(test_months)),
        }
    else:
        train_months, test_months = [], []
        progress = None

    for sym_i, symbol in enumerate(symbols):
        if args.binance:
            train_bars = download_symbol_months(symbol, train_months, progress)
            test_bars = download_symbol_months(symbol, test_months, progress)
            bars = train_bars + test_bars
            split_idx = len(train_bars)
        else:
            bars = generate_synthetic_bars(symbol, num_bars=1920, seed=42 + sym_i)
            split_idx = 1056

        closes = np.array([b["close_price"] for b in bars], dtype=np.float64)
        idx, feats, target = build_features_and_targets(closes)

        train_mask = idx < (split_idx - HORIZON_BARS)
        test_mask = idx >= split_idx
        train_feats_all.append(feats[train_mask])
        train_targets_all.append(target[train_mask])
        test_feats_all.append(feats[test_mask])
        test_targets_all.append(target[test_mask])

        # Write only the 700 warmup bars before split_idx + the OOS test bars to keep Parquet fast
        write_from = max(0, split_idx - 720)
        bar_dir = out_dir / f"derived/bars/binance/swap/time/{INTERVAL_MS}_ms/{symbol}"
        write_parquet_bars(bar_dir, bars[write_from:])
        symbol_dirs.append((symbol, bar_dir))

        s_start = int(bars[split_idx]["kline_open_time_ms"])
        s_end = int(bars[-1]["kline_close_time_ms"]) + 1
        sim_start_ms = s_start if sim_start_ms is None else min(sim_start_ms, s_start)
        sim_end_ms = s_end if sim_end_ms is None else max(sim_end_ms, s_end)

    if resolved_model is not None:
        write_backtest_config(out_dir, symbol_dirs, resolved_model, sim_start_ms, sim_end_ms, show_gui=show_gui)
        print(f"Using ONNX model -> {resolved_model} ({resolved_model.stat().st_size} bytes)")
        print(f"  Symbols   : {', '.join(symbols)} | GUI: {'on' if show_gui else 'off (no display)'}")
        return

    x_train = np.vstack(train_feats_all)
    y_train = np.concatenate(train_targets_all)
    x_test = np.vstack(test_feats_all)
    y_test = np.concatenate(test_targets_all)

    w, bias = fit_ridge(x_train, y_train)
    train_pred = x_train @ w + bias
    test_pred = x_test @ w + bias
    train_ic = float(np.corrcoef(train_pred, y_train)[0, 1])
    test_ic = float(np.corrcoef(test_pred, y_test)[0, 1])

    export_linear_onnx(model_path, w, bias)
    write_backtest_config(out_dir, symbol_dirs, model_path, sim_start_ms, sim_end_ms, show_gui=show_gui)

    print(f"Trained Ridge ONNX model -> {model_path} ({model_path.stat().st_size} bytes)")
    print(f"  Symbols   : {', '.join(symbols)}")
    print(f"  Train rows: {len(y_train)} (IC={train_ic:+.4f}) | OOS rows: {len(y_test)} (IC={test_ic:+.4f})")
    print(f"  OOS preds : min={test_pred.min():.5f}, p99={np.percentile(test_pred, 99):.5f}, max={test_pred.max():.5f}, >1.002={(test_pred > 1.002).sum()}")
    print("  Weights   :", ", ".join(f"log_rocp_{p}={val:+.4f}" for p, val in zip(LOOKBACKS, w)), f"bias={bias:.6f}")


if __name__ == "__main__":
    main()
