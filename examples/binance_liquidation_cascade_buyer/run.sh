#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
RUNNER="${RUNNER:-$REPO_ROOT/build/bin/backtest_runner}"

# Accept optional positional runner path as $1 if it doesn't start with --
if [[ $# -gt 0 && "$1" != --* ]]; then
    RUNNER="$1"
    shift
fi

WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/keronis_cascade.XXXXXX")"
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
if ! "$PYTHON" -c "import numpy, pyarrow" >/dev/null 2>&1; then
    echo "Error: numpy and pyarrow are required (using $PYTHON)." >&2
    echo "Run: cd $REPO_ROOT && python3 -m venv .venv && .venv/bin/pip install numpy pyarrow" >&2
    exit 1
fi
"$PYTHON" "$SCRIPT_DIR/train.py" "$WORK_DIR" "$@"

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
        ("total_pnl", pnl.get("total")),
        ("total_fees", summary.get("fees")),
        ("total_trades", trades.get("closed")),
        ("winning_trades", trades.get("won")),
        ("final_nav", nav.get("final")),
        ("max_drawdown_pct", nav.get("max_drawdown_pct")),
        ("total_volume", summary.get("volume")),
    ]
    print("\n=== Cascade Buyer Backtest Summary (summary.json) ===")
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
