#!/bin/bash
# tools/gate/cpu-throttle.sh checks (ADR-2390, amendment 2026-12-07): the slot cap, a dead owner's slot reclaimed, the
# load wait and its give-up, and the off switch. A private slot directory; no lock, no GPU, never the real slots.
#   tests/tools/test_cpu_throttle.sh            (the CPU suite runs it as "[gate][cputhrottle]"); exit 0 = all passed
set -u
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
LIB="$ROOT/tools/gate/cpu-throttle.sh"
TD="$(mktemp -d /tmp/avthr.XXXXXX)"
PIDS=()
cleanup() { for p in "${PIDS[@]:-}"; do [ -n "$p" ] && kill "$p" 2>/dev/null; done; rm -rf "$TD"; }
trap cleanup EXIT
fail=0
check() { if eval "$2"; then echo "ok   $1"; else echo "FAIL $1"; fail=1; fi; }

export AVGEN_CPU_SLOT_DIR="$TD/slots" AVGEN_CPU_THROTTLE_POLL=1 AVGEN_CPU_SUITE_SLOTS=1 AVGEN_CPU_LOAD_MAX=100000
unset AVGEN_CPU_THROTTLE AVGEN_CPU_WAIT_MAX_MIN

# 1. A free slot is taken at once, holds this process's pid, and release frees it.
out="$(bash -c "source '$LIB'; cpu_throttle_acquire; cat \"\$CPU_THROTTLE_SLOT/pid\"; echo \$\$; cpu_throttle_release; ls '$TD/slots'")"
pids="$(echo "$out" | grep -E '^[0-9]+$' | uniq | wc -l | tr -d ' ')"
check "free slot taken with own pid" '[ "$pids" = 1 ]'
check "release empties the slot dir" '! echo "$out" | grep -q "^slot0$"'

# 2. A live owner blocks the second run; when the owner dies its slot is reclaimed.
mkdir -p "$TD/slots/slot0"; sleep 300 & owner=$!; PIDS+=("$owner"); echo "$owner" >"$TD/slots/slot0/pid"
bash -c "source '$LIB'; cpu_throttle_acquire; echo GOT" >"$TD/b.log" 2>&1 & waiter=$!; PIDS+=("$waiter")
sleep 3
check "a live owner's slot blocks" '! grep -q GOT "$TD/b.log" && grep -q "waiting for a slot" "$TD/b.log"'
kill "$owner"; wait "$owner" 2>/dev/null
for _ in 1 2 3 4 5 6 7 8 9 10; do grep -q GOT "$TD/b.log" && break; sleep 1; done
check "a dead owner's slot is reclaimed" 'grep -q GOT "$TD/b.log"'
wait "$waiter" 2>/dev/null; rm -rf "$TD/slots"

# 3. A slot whose pid is dead is reclaimed at once.
mkdir -p "$TD/slots/slot0"; echo 999999 >"$TD/slots/slot0/pid"
out="$(bash -c "source '$LIB'; cpu_throttle_acquire" 2>&1)"
check "a stale slot is reclaimed without waiting" '! echo "$out" | grep -q "waiting for a slot"'
rm -rf "$TD/slots"

# 4. Above the load limit it waits; past the give-up it runs anyway with the warning.
out="$(AVGEN_CPU_LOAD_MAX=-1 AVGEN_CPU_WAIT_MAX_MIN=0 bash -c "source '$LIB'; cpu_throttle_acquire; echo rc=\$?" 2>&1)"
check "over the load limit: warns and runs" 'echo "$out" | grep -q "WARNING load" && echo "$out" | grep -q "rc=0"'
AVGEN_CPU_LOAD_MAX=-1 AVGEN_CPU_WAIT_MAX_MIN=1 bash -c "source '$LIB'; cpu_throttle_acquire" >"$TD/w.log" 2>&1 & p=$!
PIDS+=("$p"); sleep 3; kill "$p" 2>/dev/null; wait "$p" 2>/dev/null
out="$(cat "$TD/w.log")"
check "over the load limit: waits before the give-up" 'echo "$out" | grep -q "is above -1; waiting" && ! echo "$out" | grep -q WARNING'
rm -rf "$TD/slots"

# 5. The off switch takes no slot.
out="$(AVGEN_CPU_THROTTLE=0 bash -c "source '$LIB'; cpu_throttle_acquire; echo slot=\$CPU_THROTTLE_SLOT" 2>&1)"
check "AVGEN_CPU_THROTTLE=0 is off" 'echo "$out" | grep -q "off" && echo "$out" | grep -q "^slot=$"'

exit "$fail"
