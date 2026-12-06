#!/bin/bash
# ADR-2390: the lane the test-speed work adds is NOT in the queue, so an old gpu-lock.sh and the current one must still
# queue fairly against each other, and the unlocked CPU lane must neither take a ticket nor disturb the order.
# Runs in a private TMPDIR (never the machine's lock). Exit 0 = every check passed.
#
#   tests/tools/test_gpu_lock_interop.sh           (the CPU suite runs it as "[gpulock][adr2390]")
#
# OLD is a frozen copy of the script as it stood before this ADR (what every queued agent's worktree still runs);
# NEW is tools/gpu-lock.sh. Waiters ALTERNATE old, new, old, new... on the one lock directory and one queue directory.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
NEW="$ROOT/tools/gpu-lock.sh"
OLD="$ROOT/tests/tools/fixtures/gpu-lock-pre-2390.sh"
T="$(mktemp -d "${TMPDIR:-/tmp}/gpulocki.XXXXXX")"
export TMPDIR="$T" AVGEN_GPU_LOCK_POLL=0.1 AVGEN_GPU_LOCK_TIMEOUT=120
LOCK="$T/avgen-gpu.lock"; QUEUE="$T/avgen-gpu.queue"
FAILS=0
fail() { echo "FAIL: $*"; FAILS=$((FAILS + 1)); }
trap 'pkill -f "$T" 2>/dev/null; rm -rf "$T"' EXIT
[ -f "$OLD" ] && [ -f "$NEW" ] || { echo "FAIL: missing $OLD or $NEW"; exit 1; }

cat > "$T/job.sh" <<'EOS'
#!/bin/bash
name=$1; dur=$2
if ! mkdir "$TMPDIR/inside" 2>/dev/null; then echo "OVERLAP $name" >> "$TMPDIR/log"; fi
echo "start $name" >> "$TMPDIR/log"
if [ "$dur" = hold ]; then
    i=0; while [ ! -f "$TMPDIR/release.$name" ] && [ "$i" -lt 2400 ]; do sleep 0.05; i=$((i + 1)); done
else sleep "$dur"; fi
echo "end $name" >> "$TMPDIR/log"
rmdir "$TMPDIR/inside" 2>/dev/null
EOS
chmod +x "$T/job.sh"
wait_for() { local i=0; while ! eval "$1"; do sleep 0.1; i=$((i + 1)); [ "$i" -ge $(( $2 * 10 )) ] && return 1; done; return 0; }
arrived() { local t; for t in $(ls "$QUEUE" 2>/dev/null); do [ "$(cat "$QUEUE/$t/holder" 2>/dev/null)" = "$1" ] && [ -s "$QUEUE/$t/pid" ] && return 0; done; return 1; }
arrive() { wait_for "arrived $1" 30 || fail "waiter $1 never took a ticket"; }

# 1. A holder from the OLD script, then six waiters alternating NEW and OLD: grant order is arrival order, no overlap.
: > "$T/log"
AVGEN_AGENT=first /bin/bash "$OLD" "$T/job.sh" first hold &
wait_for '[ -s "$LOCK/pid" ]' 20 || fail "the first (old) job never took the lock"
i=0
for s in "$NEW" "$OLD" "$NEW" "$OLD" "$NEW" "$OLD"; do
    i=$((i + 1))
    AVGEN_AGENT="w$i" /bin/bash "$s" "$T/job.sh" "w$i" 0.3 &
    arrive "w$i"
done
# The unlocked lane runs meanwhile: it is a plain process that never calls gpu-lock. It must add no ticket.
before=$(ls "$QUEUE" | wc -l | tr -d ' ')
( nice -n 10 /bin/bash -c 'i=0; while [ $i -lt 20 ]; do i=$((i+1)); done; sleep 0.5' ) &
sleep 0.2
after=$(ls "$QUEUE" | wc -l | tr -d ' ')
[ "$before" = "$after" ] || fail "an unlocked process changed the queue ($before -> $after tickets)"
# --status of each script reads the other's tickets: all six waiters are listed by both.
for s in "$OLD" "$NEW"; do
    n=$(/bin/bash "$s" --status | grep -c 'waiting')
    [ "$n" = 6 ] || fail "$(basename "$s") --status lists $n waiting tickets, expected 6"
done
touch "$T/release.first"
wait
order=$(grep '^start' "$T/log" | awk '{print $2}' | tr '\n' ' ')
[ "$order" = "first w1 w2 w3 w4 w5 w6 " ] || fail "grant order across old and new scripts was '$order'"
grep -q OVERLAP "$T/log" && fail "two jobs held the GPU at once across old and new scripts"
[ -z "$(ls "$QUEUE" 2>/dev/null)" ] || fail "tickets left behind: $(ls "$QUEUE")"
[ -d "$LOCK" ] && fail "the lock was left behind"

# 2. A waiter of one script killed while queued is pruned by the OTHER script's head check, and the queue moves on.
wait_for '[ ! -d "$LOCK" ]' 10
: > "$T/log"; rm -f "$T"/release.* "$T/inside" 2>/dev/null; rmdir "$T/inside" 2>/dev/null
AVGEN_AGENT=holder /bin/bash "$NEW" "$T/job.sh" holder hold &
wait_for '[ -s "$LOCK/pid" ]' 20 || fail "holder never took the lock (prune case)"
AVGEN_AGENT=victim /bin/bash "$OLD" "$T/job.sh" victim 0.2 &
victim=$!
arrive victim
AVGEN_AGENT=after /bin/bash "$NEW" "$T/job.sh" after 0.2 &
arrive after
kill -9 "$victim" 2>/dev/null
wait_for '! kill -0 "$victim" 2>/dev/null' 10
touch "$T/release.holder"
wait
grep -q 'start after' "$T/log" || fail "the new waiter behind a killed OLD waiter never ran"
grep -q 'start victim' "$T/log" && fail "the killed old waiter ran"
[ -z "$(ls "$QUEUE" 2>/dev/null)" ] || fail "a dead old waiter's ticket was not pruned: $(ls "$QUEUE")"

if [ "$FAILS" -eq 0 ]; then echo "gpu-lock interop: all checks passed"; exit 0; fi
echo "gpu-lock interop: $FAILS check(s) failed"; exit 1
