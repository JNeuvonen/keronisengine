#!/usr/bin/env python3
"""Train and export the ONNX model + dataset + config for binance_liquidation_cascade_buyer.

Uses only Python stdlib + numpy + pyarrow (no PyTorch / scikit-learn / onnx pip
package required). Supports both an instant offline synthetic liquidation-cascade
dataset (default) and real public Binance Vision 15m USD-M futures klines
(--binance, no API key required).
"""

from __future__ import annotations

import argparse
import csv
import io
import json
import math
import struct
import urllib.request
import zipfile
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

def generate_synthetic_bars(num_bars: int = 1920) -> List[Dict[str, float]]:
    """Generate 20 days of synthetic 15m bars with periodic liquidation cascades."""
    rng = np.random.default_rng(42)
    start_ms = 1767225600000  # 2026-01-01T00:00:00Z
    price = 95000.0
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
            # Rebound over the next 4 bars (plus mild recovery over 40 bars to keep price stationary)
            fast_rebound = -drop * float(rng.uniform(0.55, 0.75))
            for k in range(1, 5):
                rebound_queue[i + k] += fast_rebound / 4.0
        else:
            ret += 0.00035  # gentle drift to keep synthetic series roughly stationary

        o = price
        c = round(o * math.exp(ret), 2)
        wick = abs(c - o) * 0.35 + o * 0.001
        hi = round(max(o, c) + wick, 2)
        lo = round(min(o, c) - wick, 2)
        vol = round(120.0 * (1.0 + 10.0 * abs(ret)), 3)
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
            "taker_buy_base_volume": round(vol * 0.48, 3),
            "taker_buy_quote_volume": round(qvol * 0.48, 2),
        })
        price = c
    return bars


def download_binance_vision_month(symbol: str, year_month: str) -> List[Dict[str, float]]:
    """Fetch free public 15m USD-M futures klines from data.binance.vision."""
    url = (
        f"https://data.binance.vision/data/futures/um/monthly/klines/"
        f"{symbol}/15m/{symbol}-15m-{year_month}.zip"
    )
    print(f"Downloading {url} ...")
    with urllib.request.urlopen(url, timeout=60) as resp:
        raw_zip = resp.read()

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
    bar_dir: Path,
    model_path: Path,
    symbol: str,
    sim_start_ms: int,
    sim_end_ms: int,
) -> Path:
    base_asset = symbol[:-4] if symbol.endswith("USDT") else symbol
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
                "trade_tickers": [
                    {
                        "id": 1,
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
                    }
                ],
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
                "percentage_max_position": 0.2,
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
            "ohlcv_klines": [
                {
                    "path": str(bar_dir),
                    "symbol": symbol,
                    "exchange_name": "binance",
                    "market_type": "swap",
                }
            ],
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
        "show_realtime_dashboard": False,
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
    parser.add_argument("--symbol", default="BTCUSDT", help="Binance USD-M symbol (default: BTCUSDT)")
    parser.add_argument("--train-month", default="2025-11", help="Training month YYYY-MM (with --binance)")
    parser.add_argument("--test-month", default="2025-12", help="Out-of-sample test month YYYY-MM (with --binance)")
    args = parser.parse_args()

    out_dir = args.out_dir.resolve()
    bar_dir = out_dir / f"derived/bars/binance/swap/time/{INTERVAL_MS}_ms/{args.symbol}"
    model_path = out_dir / "model.onnx"
    out_dir.mkdir(parents=True, exist_ok=True)

    if args.binance:
        train_bars = download_binance_vision_month(args.symbol, args.train_month)
        test_bars = download_binance_vision_month(args.symbol, args.test_month)
        bars = train_bars + test_bars
        split_idx = len(train_bars)
    else:
        bars = generate_synthetic_bars(num_bars=1920)
        split_idx = 1056  # First 11 days train (including 672-bar warmup), last 9 days OOS

    closes = np.array([b["close_price"] for b in bars], dtype=np.float64)
    idx, feats, target = build_features_and_targets(closes)

    train_mask = idx < (split_idx - HORIZON_BARS)
    test_mask = idx >= split_idx
    w, bias = fit_ridge(feats[train_mask], target[train_mask])

    train_pred = feats[train_mask] @ w + bias
    test_pred = feats[test_mask] @ w + bias
    train_ic = float(np.corrcoef(train_pred, target[train_mask])[0, 1])
    test_ic = float(np.corrcoef(test_pred, target[test_mask])[0, 1])

    export_linear_onnx(model_path, w, bias)
    write_parquet_bars(bar_dir, bars)

    sim_start_ms = int(bars[split_idx]["kline_open_time_ms"])
    sim_end_ms = int(bars[-1]["kline_close_time_ms"]) + 1
    write_backtest_config(out_dir, bar_dir, model_path, args.symbol, sim_start_ms, sim_end_ms)

    print(f"Trained Ridge ONNX model -> {model_path} ({model_path.stat().st_size} bytes)")
    print(f"  Train bars: {int(train_mask.sum())} (IC={train_ic:+.4f}) | OOS bars: {int(test_mask.sum())} (IC={test_ic:+.4f})")
    print("  Weights   :", ", ".join(f"log_rocp_{p}={val:+.4f}" for p, val in zip(LOOKBACKS, w)), f"bias={bias:.6f}")


if __name__ == "__main__":
    main()
