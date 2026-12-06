#!/bin/bash
# Run one Catch2 binary the way a gate must (ADR-2390): always `-d yes`, the binary's OWN exit code, a log, and the
# slowest cases printed at the end.
#
#   tools/gate/run-binary.sh LOG BINARY [catch2 args...]
#
# Writes LOG (stdout + stderr of the binary, then a `BINARY_EXIT=<n>` line), prints the exit code, the verdict line
# and the ten slowest cases, and exits with the binary's own status. It takes NO lock: wrap the whole call yourself
# when the binary needs it (`tools/gpu-lock.sh tools/gate/run-binary.sh LOG ./build/release/tests/avgen_render_tests`).
# A caller's own `-d yes` is harmless (Catch2 takes the last). Without durations a gate log cannot say which cases
# make the hold long -- no full duration list existed in any gate log before this.
set -uo pipefail
LOG="${1:?usage: run-binary.sh LOG BINARY [catch2 args...]}"; shift
BIN="${1:?usage: run-binary.sh LOG BINARY [catch2 args...]}"; shift
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
s0=$(date +%s)
"$BIN" "$@" -d yes > "$LOG" 2>&1
rc=$?
echo "BINARY_EXIT=$rc" >> "$LOG"
echo "exit $rc, wall $(( $(date +%s) - s0 )) s: $(grep -E '^(All tests passed|test cases:)' "$LOG" | tail -1)"
"$HERE/slowest.py" "$LOG" -n 10 || true
exit "$rc"
