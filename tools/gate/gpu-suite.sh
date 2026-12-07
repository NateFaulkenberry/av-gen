#!/bin/bash
# The GPU suite as a gate runs it (ADR-2390): one process, `-d yes`, a verdict a program can read. Run it INSIDE a hold.
#
#   tools/gpu-lock.sh tools/gate/gpu-suite.sh BINARY OUTDIR [catch2 filter]
#
# OUTDIR/result.json lists failure_names, skipped, expected_failure_names and the slowest cases (tools/ci/catch2_run.py,
# the same reader the CPU gates use). Then `tools/gate/mainref.py failures --tree MAIN --suite gpu --result
# OUTDIR/result.json` says which failures are new against the main reference record, in place of re-running main.
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BIN="${1:?usage: gpu-suite.sh BINARY OUTDIR [filter]}"; OUT="${2:?OUTDIR required}"; FILTER="${3:-}"
mkdir -p "$OUT"
args=(run --binary "$BIN" --name gpu --label "GPU suite, under the lock" --out "$OUT" --shards 1 --timeout-min 240)
[ -n "$FILTER" ] && args+=(--filter "$FILTER")
python3 "$ROOT/tools/ci/catch2_run.py" "${args[@]}"
rc=$?
echo "gpu-suite: exit $rc"
exit "$rc"
