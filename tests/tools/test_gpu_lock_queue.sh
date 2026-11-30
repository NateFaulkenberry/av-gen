#!/bin/bash
# The GPU lock's ticket queue (tools/gpu-lock.sh, "FIRST COME, FIRST SERVED"). Runs in a private TMPDIR, so it
# never touches the machine's real lock. Exit 0 = every check passed; the failing check is printed otherwise.
#
#   tests/tools/test_gpu_lock_queue.sh            (the CPU suite runs it as "[gpulock]")
#
# Checks 9-13 (ADR-2300) mix in the engine's own lock through avgen_gpulock_probe, one api::GpuLock waiter built with
# the tests (AVGEN_GPULOCK_PROBE, or build/release/tests/), and a frozen phase-1 copy of the script.
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SCRIPT="$ROOT/tools/gpu-lock.sh"
PHASE1="$ROOT/tests/tools/fixtures/gpu-lock-phase1.sh"
PROBE="${AVGEN_GPULOCK_PROBE:-$ROOT/build/release/tests/avgen_gpulock_probe}"
T="$(mktemp -d "${TMPDIR:-/tmp}/gpulockq.XXXXXX")"
export TMPDIR="$T" AVGEN_GPU_LOCK_POLL=0.1 AVGEN_GPU_LOCK_TIMEOUT=120
LOCK="$T/avgen-gpu.lock"
QUEUE="$T/avgen-gpu.queue"
FAILS=0
fail() { echo "FAIL: $*"; FAILS=$((FAILS + 1)); }
cleanup() { pkill -f "$T" 2>/dev/null; rm -rf "$T"; }
trap cleanup EXIT

# A job that records when it starts and ends, and whether anyone else held the GPU with it.
cat > "$T/job.sh" <<'EOF'
#!/bin/bash
name=$1; dur=$2
if ! mkdir "$TMPDIR/inside" 2>/dev/null; then echo "OVERLAP $name" >> "$TMPDIR/log"; fi
echo "start $name" >> "$TMPDIR/log"
sleep "$dur"
echo "end $name" >> "$TMPDIR/log"
rmdir "$TMPDIR/inside" 2>/dev/null
EOF
chmod +x "$T/job.sh"

wait_for() { # condition, seconds
    local i=0
    while ! eval "$1"; do sleep 0.1; i=$((i + 1)); [ "$i" -ge $(( $2 * 10 )) ] && return 1; done
    return 0  # a while loop returns its body's last status, which here is the false `-ge` test
}

# How many tickets are waiting. Launches below wait for the previous waiter's ticket before starting the next, so
# arrival order is set by the test, not by how fast a loaded machine starts each bash (the suite runs this under load).
tickets() { ls "$QUEUE" 2>/dev/null | grep -cE '^[0-9]{10}$'; }

# 1. Arrival order is grant order: one holder, then six waiters arriving 0.3 s apart.
: > "$T/log"
AVGEN_AGENT=first /bin/bash "$SCRIPT" "$T/job.sh" first 4 &
wait_for '[ -f "$LOCK/pid" ]' 5 || fail "the first job never took the lock"
for i in 1 2 3 4 5 6; do
    AVGEN_AGENT="w$i" /bin/bash "$SCRIPT" "$T/job.sh" "w$i" 0.3 &
    wait_for "[ \$(tickets) -ge $i ]" 10 || fail "waiter w$i never took a ticket"
done
wait
order=$(grep '^start' "$T/log" | awk '{print $2}' | tr '\n' ' ')
[ "$order" = "first w1 w2 w3 w4 w5 w6 " ] || fail "grant order was '$order', expected arrival order"
grep -q OVERLAP "$T/log" && fail "two jobs held the GPU at once (FIFO case)"
[ -z "$(ls "$QUEUE" 2>/dev/null)" ] || fail "tickets left behind: $(ls "$QUEUE")"
[ -d "$LOCK" ] && fail "the lock was left behind"

# 2. A waiter killed while queued: its ticket goes, the next waiter still gets its turn.
: > "$T/log"
AVGEN_AGENT=holder /bin/bash "$SCRIPT" "$T/job.sh" holder 5 &
wait_for '[ -f "$LOCK/pid" ]' 10 || fail "holder never took the lock"
AVGEN_AGENT=victim /bin/bash "$SCRIPT" "$T/job.sh" victim 0.2 &
victim=$!
wait_for '[ $(tickets) -ge 1 ]' 10 || fail "the victim never took a ticket"
AVGEN_AGENT=after /bin/bash "$SCRIPT" "$T/job.sh" after 0.2 &
wait_for '[ $(tickets) -ge 2 ]' 10 || fail "the waiter after the victim never took a ticket"
kill -9 "$victim" 2>/dev/null
wait
grep -q 'start after' "$T/log" || fail "the waiter behind a killed waiter never ran"
grep -q 'start victim' "$T/log" && fail "the killed waiter ran"
[ -z "$(ls "$QUEUE" 2>/dev/null)" ] || fail "a dead waiter's ticket was not pruned: $(ls "$QUEUE")"

# 3. A timeout removes its own ticket and exits 75.
AVGEN_AGENT=holder /bin/bash "$SCRIPT" "$T/job.sh" holder 3 &
wait_for '[ -f "$LOCK/pid" ]' 5 || fail "holder never took the lock (timeout case)"
AVGEN_GPU_LOCK_TIMEOUT=0 AVGEN_AGENT=impatient /bin/bash "$SCRIPT" true
rc=$?
[ "$rc" -eq 75 ] || fail "a timed-out waiter exited $rc, expected 75"
[ -z "$(ls "$QUEUE" 2>/dev/null)" ] || fail "a timed-out waiter left its ticket: $(ls "$QUEUE")"
wait

# 4. A TERM while queued removes the ticket and ends the waiter (it must not keep waiting).
AVGEN_AGENT=holder /bin/bash "$SCRIPT" "$T/job.sh" holder 2 &
wait_for '[ -f "$LOCK/pid" ]' 5 || fail "holder never took the lock (TERM case)"
AVGEN_AGENT=termed /bin/bash "$SCRIPT" "$T/job.sh" termed 0.1 &
termed=$!
wait_for '[ $(tickets) -ge 1 ]' 10 || fail "the TERMed waiter never took a ticket"
kill -TERM "$termed"
wait_for '! kill -0 "$termed" 2>/dev/null' 10 || fail "a TERMed waiter kept waiting"
wait
[ -z "$(ls "$QUEUE" 2>/dev/null)" ] || fail "a TERMed waiter left its ticket: $(ls "$QUEUE")"

# 5. Mixed with an old-protocol waiter (a bare mkdir race, as an older copy of the script or the C++ lock does):
#    never two holders.
: > "$T/log"
oldstyle() {
    while ! mkdir "$LOCK" 2>/dev/null; do sleep 0.1; done
    echo $$ > "$LOCK/pid.$$" && mv "$LOCK/pid.$$" "$LOCK/pid"
    "$T/job.sh" old 0.5
    rm -rf "$LOCK"
}
AVGEN_AGENT=n1 /bin/bash "$SCRIPT" "$T/job.sh" n1 0.5 &
sleep 0.1
oldstyle &
for i in 2 3 4; do AVGEN_AGENT="n$i" /bin/bash "$SCRIPT" "$T/job.sh" "n$i" 0.5 & sleep 0.1; done
wait
grep -q OVERLAP "$T/log" && fail "two jobs held the GPU at once (mixed old/new case)"
[ "$(grep -c '^start' "$T/log")" -eq 5 ] || fail "not every job ran in the mixed case: $(grep -c '^start' "$T/log")/5"

# 6. A kill -9 of the holder: the stale reclaim still lets the queue move.
: > "$T/log"
AVGEN_AGENT=doomed /bin/bash "$SCRIPT" /bin/sleep 30 &
doomed=$!
wait_for '[ -f "$LOCK/pid" ]' 5 || fail "doomed never took the lock"
AVGEN_AGENT=next /bin/bash "$SCRIPT" "$T/job.sh" next 0.1 &
sleep 0.3
pkill -9 -P "$doomed" 2>/dev/null   # its own sleep only, never anyone else's
kill -9 "$doomed"
wait_for 'grep -q "end next" "$T/log"' 10 || fail "the queue did not move after the holder was killed"
wait

# 7. A recycled pid (a live process that is not a waiter) on the head ticket does not stall the queue.
mkdir -p "$QUEUE/0000000001"
sleep 60 & stranger=$!
echo "$stranger" > "$QUEUE/0000000001/pid"
echo stranger > "$QUEUE/0000000001/holder"
: > "$T/log"
AVGEN_AGENT=behind /bin/bash "$SCRIPT" "$T/job.sh" behind 0.1 &
wait_for 'grep -q "end behind" "$T/log"' 10 || fail "a recycled pid on the head ticket stalled the queue"
kill "$stranger" 2>/dev/null
wait

# 8. --status: free, then the holder and the queue in order.
[ "$(/bin/bash "$SCRIPT" --status | head -1)" = "free" ] || fail "--status on a free lock: $(/bin/bash "$SCRIPT" --status)"
AVGEN_AGENT=busy /bin/bash "$SCRIPT" /bin/sleep 6 &
wait_for '[ -f "$LOCK/holder" ] && [ -s "$LOCK/holder" ]' 5
AVGEN_AGENT=q1 /bin/bash "$SCRIPT" true &
wait_for '[ $(tickets) -ge 1 ]' 10 || fail "q1 never took a ticket"
AVGEN_AGENT=q2 /bin/bash "$SCRIPT" true &
wait_for '[ $(tickets) -ge 2 ]' 10 || fail "q2 never took a ticket"
status=$(/bin/bash "$SCRIPT" --status)
echo "$status" | head -1 | grep -q '^held by busy' || fail "--status holder line: $(echo "$status" | head -1)"
[ "$(echo "$status" | sed -n 2p | awk '{print $2}')" = "q1" ] || fail "--status queue order: $status"
[ "$(echo "$status" | sed -n 3p | awk '{print $2}')" = "q2" ] || fail "--status queue order: $status"
wait

# ---- ADR-2300: the engine's lock in the queue ----------------------------------------------------------------------
[ -x "$PROBE" ] || { fail "no avgen_gpulock_probe at '$PROBE' (build the tests, or set AVGEN_GPULOCK_PROBE)"; PROBE=/usr/bin/false; }
all_tickets() { ls "$QUEUE" 2>/dev/null | grep -cE '^[0-9]{10}(\.[ei])?$'; }
# Arrival order is set by the test: each launch waits for the previous waiter's ticket (any kind), never a sleep.
arrive() { wait_for "[ \$(all_tickets) -ge $1 ]" 20 || fail "waiter $1 never took a ticket"; }
probe() { "$PROBE" "$1" "$2" 100 "$T/job.sh" "$2" "$3"; } # lane name job-seconds
starts() { grep '^start' "$T/log" | awk '{print $2}' | tr '\n' ' '; }

# 9. Script and engine waiters, staggered: granted in arrival order across kinds, one number space.
: > "$T/log"
AVGEN_AGENT=h0 /bin/bash "$SCRIPT" "$T/job.sh" h0 6 &
wait_for '[ -f "$LOCK/pid" ]' 5 || fail "h0 never took the lock"
AVGEN_AGENT=s1 /bin/bash "$SCRIPT" "$T/job.sh" s1 0.3 & arrive 1
probe normal c1 0.3 & arrive 2
AVGEN_AGENT=s2 /bin/bash "$SCRIPT" "$T/job.sh" s2 0.3 & arrive 3
probe normal c2 0.3 & arrive 4
wait
[ "$(starts)" = "h0 s1 c1 s2 c2 " ] || fail "mixed grant order was '$(starts)', expected h0 s1 c1 s2 c2"
grep -q OVERLAP "$T/log" && fail "two jobs held the GPU at once (mixed kinds)"
[ -z "$(ls "$QUEUE" 2>/dev/null)" ] || fail "tickets left behind (mixed kinds): $(ls "$QUEUE")"

# 10. Interactive engine waiters arriving last are served next, in their own order, and never pre-empt the holder.
: > "$T/log"
AVGEN_AGENT=h /bin/bash "$SCRIPT" "$T/job.sh" h 6 &
wait_for '[ -f "$LOCK/pid" ]' 5 || fail "h never took the lock (interactive case)"
AVGEN_AGENT=n1 /bin/bash "$SCRIPT" "$T/job.sh" n1 0.3 & arrive 1
probe normal n2 0.3 & arrive 2
probe interactive i1 0.3 & arrive 3
probe interactive i2 0.3 & arrive 4
wait
[ "$(starts)" = "h i1 i2 n1 n2 " ] || fail "interactive grant order was '$(starts)', expected h i1 i2 n1 n2"
[ "$(sed -n 2p "$T/log")" = "end h" ] || fail "the holder was pre-empted: $(tr '\n' ',' < "$T/log")"
grep -q OVERLAP "$T/log" && fail "two jobs held the GPU at once (interactive case)"
[ -z "$(ls "$QUEUE" 2>/dev/null)" ] || fail "tickets left behind (interactive case): $(ls "$QUEUE")"

# 11. An engine waiter killed with -9 while queued: its ticket is pruned and the queue moves on.
: > "$T/log"
AVGEN_AGENT=h /bin/bash "$SCRIPT" "$T/job.sh" h 6 &
wait_for '[ -f "$LOCK/pid" ]' 5 || fail "h never took the lock (kill case)"
"$PROBE" normal victim 100 "$T/job.sh" victim 0.2 &
victim=$!
arrive 1
AVGEN_AGENT=after /bin/bash "$SCRIPT" "$T/job.sh" after 0.2 &
arrive 2
ls "$QUEUE" | grep -qE '^[0-9]{10}\.e$' || fail "the engine waiter took no .e ticket: $(ls "$QUEUE")"
kill -9 "$victim" 2>/dev/null
wait
grep -q 'start after' "$T/log" || fail "the waiter behind a killed engine waiter never ran"
grep -q 'start victim' "$T/log" && fail "the killed engine waiter ran"
[ -z "$(ls "$QUEUE" 2>/dev/null)" ] || fail "a killed engine waiter's ticket was not pruned: $(ls "$QUEUE")"

# 12. A phase-1 copy of the script mixed in (it ignores .e/.i tickets): still never two on the GPU, sampled every
#     50 ms besides the jobs' own check.
: > "$T/log"
( while :; do
    n=$(pgrep -f "^/bin/bash $T/job.sh" | wc -l | tr -d ' ')
    [ "$n" -gt 1 ] && echo "SHARED $n" >> "$T/log"
    sleep 0.05
  done ) &
sampler=$!
AVGEN_AGENT=p1 /bin/bash "$PHASE1" "$T/job.sh" p1 0.4 & sleep 0.1
probe normal e1 0.4 & sleep 0.1
AVGEN_AGENT=s1 /bin/bash "$SCRIPT" "$T/job.sh" s1 0.4 & sleep 0.1
AVGEN_AGENT=p2 /bin/bash "$PHASE1" "$T/job.sh" p2 0.4 & sleep 0.1
probe interactive i1 0.4 & sleep 0.1
probe normal e2 0.4 & sleep 0.1
AVGEN_AGENT=s2 /bin/bash "$SCRIPT" "$T/job.sh" s2 0.4 &
wait_for '[ "$(grep -c "^end" "$T/log")" -ge 7 ]' 30 || fail "not every job ran with a phase-1 copy mixed in: $(starts)"
kill "$sampler" 2>/dev/null
wait
grep -qE 'OVERLAP|SHARED' "$T/log" && fail "the GPU was shared with a phase-1 copy mixed in: $(grep -E 'OVERLAP|SHARED' "$T/log" | head -3)"
[ -z "$(ls "$QUEUE" 2>/dev/null)" ] || fail "tickets left behind (phase-1 mix): $(ls "$QUEUE")"

# 13. --status names each kind, in the order they are served.
AVGEN_AGENT=busy /bin/bash "$SCRIPT" /bin/sleep 8 &
wait_for '[ -f "$LOCK/holder" ] && [ -s "$LOCK/holder" ]' 5
AVGEN_AGENT=q1 /bin/bash "$SCRIPT" true & arrive 1
"$PROBE" normal q2 100 true & arrive 2
"$PROBE" interactive q3 100 true & arrive 3
status=$(/bin/bash "$SCRIPT" --status)
echo "$status" | sed -n 2p | grep -qE '^  #[0-9]+ q3 \(pid [0-9]+, 0 min, waiting, interactive\)$' || fail "--status interactive line: $status"
echo "$status" | sed -n 3p | grep -qE '^  #[0-9]+ q1 \(pid [0-9]+, 0 min, waiting\)$' || fail "--status script line: $status"
echo "$status" | sed -n 4p | grep -qE '^  #[0-9]+ q2 \(pid [0-9]+, 0 min, waiting, engine\)$' || fail "--status engine line: $status"
wait

if [ "$FAILS" -eq 0 ]; then echo "gpu-lock queue: all checks passed"; exit 0; fi
echo "gpu-lock queue: $FAILS check(s) failed"; exit 1
