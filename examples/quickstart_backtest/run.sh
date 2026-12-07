#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
RUNNER="${1:-$REPO_ROOT/build/bin/backtest_runner}"
WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/keronis_quickstart.XXXXXX")"
if [[ "${KEEP_WORK_DIR:-0}" != "1" ]]; then
    trap 'rm -rf "$WORK_DIR"' EXIT
fi

mkdir -p "$WORK_DIR/results"
if [[ -z "${PYTHON:-}" ]]; then
    if [[ -x "$REPO_ROOT/.venv/bin/python" ]]; then
        PYTHON="$REPO_ROOT/.venv/bin/python"
    else
        PYTHON="python3"
    fi
fi
if ! "$PYTHON" -c "import pyarrow" >/dev/null 2>&1; then
    echo "Error: pyarrow is required (using $PYTHON)." >&2
    echo "Run: cd $REPO_ROOT && python3 -m venv .venv && .venv/bin/pip install pyarrow" >&2
    exit 1
fi
"$PYTHON" "$SCRIPT_DIR/generate_sample_data.py" "$WORK_DIR"

DATA_DIR_ROOT="$WORK_DIR" "$RUNNER" "$WORK_DIR/config.json"

"$PYTHON" - "$WORK_DIR/results" "${KEEP_WORK_DIR:-0}" << 'PY'
import json, sys
from pathlib import Path

res = Path(sys.argv[1])
keep = sys.argv[2] == "1"
summary_path = res / "summary.json"
trades_path = res / "trades.json"
if summary_path.exists():
    summary = json.loads(summary_path.read_text())
    pnl = summary.get("pnl") if isinstance(summary.get("pnl"), dict) else {}
    trades = summary.get("trades") if isinstance(summary.get("trades"), dict) else {}
    nav = summary.get("nav") if isinstance(summary.get("nav"), dict) else {}
    rows = [
        ("total_pnl", pnl.get("total", summary.get("total_pnl"))),
        ("total_fees", summary.get("fees", summary.get("total_fees"))),
        ("total_trades", trades.get("closed", summary.get("total_trades"))),
        ("winning_trades", trades.get("won", summary.get("winning_trades"))),
        ("final_nav", nav.get("final")),
        ("max_drawdown_pct", nav.get("max_drawdown_pct", summary.get("max_drawdown"))),
        ("total_volume", summary.get("volume", summary.get("total_volume"))),
    ]
    print("\n=== Quickstart Backtest Summary (summary.json) ===")
    for k, v in rows:
        if v is not None:
            print(f"  {k:16s}: {v}")
if trades_path.exists():
    emitted = json.loads(trades_path.read_text())
    if keep:
        print(f"  emitted_trades  : {len(emitted)} (saved in {res})")
    else:
        print(f"  emitted_trades  : {len(emitted)} (re-run with KEEP_WORK_DIR=1 to keep JSON artifacts)")
PY
