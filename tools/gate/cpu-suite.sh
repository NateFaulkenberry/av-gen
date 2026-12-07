#!/bin/bash
# The CPU suite as a gate runs it (ADR-2390): the untagged 99% sharded and OFF the lock, the [needs-lock] cases ON it.
#
#   tools/gate/cpu-suite.sh plan     BINARY               count check only: ~[needs-lock] + [needs-lock]~[.] == the default set
#   tools/gate/cpu-suite.sh unlocked BINARY OUTDIR [N]    the untagged cases in N (default 4) niced shards; takes no lock
#                                                         (waits first for one of 2 machine-wide slots and a load under
#                                                         the core count: tools/gate/cpu-throttle.sh)
#   tools/gate/cpu-suite.sh locked   BINARY OUTDIR        the [needs-lock] cases, one process; run INSIDE a lock hold
#
# A gate is then:
#     tools/gate/preflight.sh --tree "$H" || exit 3                    # before any ticket
#     tools/gate/cpu-suite.sh unlocked "$B" "$R/cpu" 4                 # no ticket: runs while others hold the GPU
#     tools/gpu-lock.sh "$SCRIPT_FOR_THE_HOLD"                         # inside it: cpu-suite.sh locked, then the GPU suite
#
# `unlocked` runs at nice 10 so it yields to whoever holds the GPU, and with no more than 4 processes, each with a short
# TMPDIR under /tmp (the socket-path limit above). The framework probe is NOT part of it: it is an audit tool. The exit code is
# 0 only when both counts add up AND every shard's own exit code and XML agree (tools/ci/catch2_run.py). Never run
# `[needs-lock]` outside the lock: those cases open CoreVideo, CoreAudio and CoreMIDI, or assert wall-clock budgets.
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
MODE="${1:?usage: cpu-suite.sh plan|unlocked|locked BINARY [OUTDIR] [SHARDS]}"
BIN="${2:?usage: cpu-suite.sh plan|unlocked|locked BINARY [OUTDIR] [SHARDS]}"

listed() { "$BIN" "$@" --list-tests 2>/dev/null | grep -E '^[0-9]+ (matching )?test cases?' | grep -oE '^[0-9]+'; }
all=$(listed); free=$(listed '~[needs-lock]'); locked=$(listed '[needs-lock]~[.]')
if [ -z "$all" ] || [ -z "$free" ] || [ -z "$locked" ] || [ "$locked" = 0 ] || [ $((free + locked)) != "$all" ]; then
    echo "cpu-suite: the split does not add up: default ${all:-?} cases, unlocked ${free:-?}, [needs-lock] ${locked:-?}" >&2
    exit 2
fi
echo "cpu-suite: $all cases = $free unlocked + $locked [needs-lock]"
[ "$MODE" = plan ] && exit 0

OUT="${3:?OUTDIR required}"; mkdir -p "$OUT"
case "$MODE" in
    unlocked)
        N="${4:-4}"
        # At most 2 unlocked suites machine-wide, and only while the load is under the core count (cpu-throttle.sh).
        source "$ROOT/tools/gate/cpu-throttle.sh"
        trap 'cpu_throttle_release' EXIT
        cpu_throttle_acquire
        # Each shard's TMPDIR must be SHORT: the control-plane cases bind a unix socket under it and sun_path is 104
        # bytes. A shard under a long output path failed 35 cases and segfaulted (ADR-2390, diagnosed 2026-12-06).
        SHORT="$(mktemp -d /tmp/avts.XXXXXX)"
        trap 'rm -rf "$SHORT"; cpu_throttle_release' EXIT
        # No lock by design. The seed is fixed per call so the shards are one partition of one order.
        nice -n 10 python3 "$ROOT/tools/ci/catch2_run.py" run --binary "$BIN" --name cpu-unlocked \
            --label "CPU suite, untagged, no lock" --out "$OUT" --shards "$N" --tmp-base "$SHORT" --filter '~[needs-lock]' \
            --seed "${AVGEN_SEED:-$(( $(date +%s) % 2147483647 ))}" --timeout-min 180
        rc=$?
        echo "cpu-suite: unlocked exit $rc"
        exit "$rc"
        ;;
    locked)
        if ! python3 - <<'PY'
import os, subprocess, sys
pid = os.getppid()
for _ in range(40):
    out = subprocess.run(["ps", "-o", "ppid=,command=", "-p", str(pid)], capture_output=True, text=True).stdout.strip()
    if not out: sys.exit(1)
    ppid, _, cmd = out.partition(" ")
    if "gpu-lock" in cmd: sys.exit(0)
    pid = int(ppid.strip() or 0)
    if pid <= 1: sys.exit(1)
sys.exit(1)
PY
        then echo "cpu-suite: 'locked' runs only inside tools/gpu-lock.sh (it opens CoreVideo/CoreAudio/CoreMIDI)" >&2; exit 2; fi
        python3 "$ROOT/tools/ci/catch2_run.py" run --binary "$BIN" --name cpu-needs-lock \
            --label "CPU suite, [needs-lock], under the lock" --out "$OUT" --shards 1 --filter '[needs-lock]~[.]' \
            --seed "${AVGEN_SEED:-$(( $(date +%s) % 2147483647 ))}" --timeout-min 120
        rc=$?
        echo "cpu-suite: locked exit $rc"
        exit "$rc"
        ;;
    *) echo "cpu-suite: unknown mode '$MODE'" >&2; exit 2 ;;
esac
