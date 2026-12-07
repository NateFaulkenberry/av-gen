#!/bin/bash
# The owner's GPU queue tool (tools/avgen-gpu-queue, ADR-2390) against fake holders and waiters. Runs in a private
# TMPDIR, so it never touches the machine's real lock or queue. Exit 0 = every check passed.
#
#   tests/tools/test_gpu_queue_tool.sh            (the CPU suite runs it as "[gpuqueuetool]")
#
# The waiters are job.sh processes under a COPY of tools/gpu-lock.sh. Checks that need the engine's own tickets use
# avgen_gpulock_probe (AVGEN_GPULOCK_PROBE, or build/release/tests/); without it they are skipped, and said so.
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
TOOL="$ROOT/tools/avgen-gpu-queue"
PHASE1="$ROOT/tests/tools/fixtures/gpu-lock-phase1.sh"
PROBE="${AVGEN_GPULOCK_PROBE:-$ROOT/build/release/tests/avgen_gpulock_probe}"
T="$(mktemp -d "${TMPDIR:-/tmp}/gpuqtool.XXXXXX")"
export TMPDIR="$T" AVGEN_GPU_LOCK_POLL=0.1 AVGEN_GPU_LOCK_TIMEOUT=120
LOCK="$T/avgen-gpu.lock"
QUEUE="$T/avgen-gpu.queue"
STATE="$T/avgen-gpu.owner-pause"
ACTIONS="$T/avgen-gpu.owner-actions.log"
mkdir -p "$T/bin"
cp "$ROOT/tools/gpu-lock.sh" "$T/bin/gpu-lock.sh"
SCRIPT="$T/bin/gpu-lock.sh"
FAILS=0
fail() { echo "FAIL: $*"; FAILS=$((FAILS + 1)); }
cleanup() {
    "$TOOL" resume >/dev/null 2>&1
    local p
    for p in $(ps -axo pid=,command= | awk -v t="$T" 'index($0, t) { print $1 }'); do
        [ "$p" != "$$" ] && kill -9 "$p" 2>/dev/null
    done
    rm -rf "$T"
}
trap cleanup EXIT

cat > "$T/job.sh" <<'EOF'
#!/bin/bash
name=$1; dur=$2
if ! mkdir "$TMPDIR/inside" 2>/dev/null; then echo "OVERLAP $name" >> "$TMPDIR/log"; fi
echo "start $name" >> "$TMPDIR/log"
if [ "$dur" = hold ]; then   # held until the test touches $TMPDIR/release.<name> (capped at 120 s)
    i=0; while [ ! -f "$TMPDIR/release.$name" ] && [ "$i" -lt 2400 ]; do sleep 0.05; i=$((i + 1)); done
else
    sleep "$dur"
fi
echo "end $name" >> "$TMPDIR/log"
rmdir "$TMPDIR/inside" 2>/dev/null
EOF
chmod +x "$T/job.sh"
# A stand-in for an engine process: its command line contains "avgen", so its .e/.i ticket counts as live.
cat > "$T/avgen-fake.sh" <<'EOF'
#!/bin/bash
while :; do sleep 1; done
EOF
chmod +x "$T/avgen-fake.sh"

wait_for() { local i=0; while ! eval "$1"; do sleep 0.1; i=$((i + 1)); [ "$i" -ge $(( $2 * 10 )) ] && return 1; done; return 0; }
arrived() { local t; for t in $(ls "$QUEUE" 2>/dev/null); do [ "$(cat "$QUEUE/$t/holder" 2>/dev/null)" = "$1" ] && [ -s "$QUEUE/$t/pid" ] && return 0; done; return 1; }
arrive() { wait_for "arrived $1" 30 || fail "waiter $1 never took a ticket"; }
release() { touch "$T/release.$1"; }
holder_pid() { cat "$LOCK/pid" 2>/dev/null; }
pstate() { ps -o state= -p "$1" 2>/dev/null | tr -d ' ' | cut -c1; }
starts() { grep '^start' "$T/log" | awk '{print $2}' | tr '\n' ' '; }
settle() {
    "$TOOL" resume >/dev/null 2>&1
    wait_for '[ ! -d "$LOCK" ] && [ -z "$(ls "$QUEUE" 2>/dev/null)" ]' 30 || fail "check $1 started on a busy lock or queue: $(ls "$QUEUE" 2>/dev/null)"
    : > "$T/log"; rm -f "$T"/release.* "$ACTIONS"
}
# A ticket made by hand for a stand-in engine / interactive waiter.
fake_ticket() { # suffix agent -> sets FAKE_PID
    local n d
    n=$(ls "$QUEUE" 2>/dev/null | grep -oE '^[0-9]{10}' | sort | tail -1); n=$(( ${n:+10#$n} + 1 ))
    d="$QUEUE/$(printf '%010d' "$n")$1"
    mkdir -p "$d"; echo "$2" > "$d/holder"; date +%s > "$d/since"
    bash "$T/avgen-fake.sh" & FAKE_PID=$!
    disown "$FAKE_PID" 2>/dev/null
    echo "$FAKE_PID" > "$d/pid.x" && mv "$d/pid.x" "$d/pid"
    FAKE_DIR="$d"
}
drop_fake() { kill -9 "$FAKE_PID" 2>/dev/null; rm -rf "$FAKE_DIR"; }

settle 0
# 0. help names every command and marks the destructive ones; unknown commands fail; free lock reads free.
h=$("$TOOL" help)
for w in status watch pause force-pause resume kill; do echo "$h" | grep -q "^  $w" || fail "help misses '$w'"; done
echo "$h" | grep 'force-pause' | grep -q DESTRUCTIVE || fail "help does not mark force-pause destructive"
echo "$h" | grep '^  kill' | grep -q DESTRUCTIVE || fail "help does not mark kill destructive"
"$TOOL" nonsense >/dev/null 2>&1 && fail "an unknown command exited 0"
"$TOOL" status | head -1 | grep -q 'FREE' || fail "status on a free lock: $("$TOOL" status | head -1)"
"$TOOL" resume | grep -q 'no owner pause' || fail "resume with no pause active: $("$TOOL" resume)"

# 1. status: the holder, and the queue in serve order -- an .i ahead of plain tickets that arrived before it.
settle 1
AVGEN_AGENT=holder1 /bin/bash "$SCRIPT" "$T/job.sh" holder1 hold &
wait_for '[ -s "$LOCK/pid" ] && [ -s "$LOCK/holder" ]' 20 || fail "holder1 never took the lock"
AVGEN_AGENT=w1 /bin/bash "$SCRIPT" "$T/job.sh" w1 0.2 & arrive w1
AVGEN_AGENT=w2 /bin/bash "$SCRIPT" "$T/job.sh" w2 0.2 & arrive w2
fake_ticket .e eng1; E1=$FAKE_DIR; EPID=$FAKE_PID
fake_ticket .i show1; I1=$FAKE_DIR; IPID=$FAKE_PID
out=$("$TOOL" status)
echo "$out" | grep -q 'BUSY' || fail "status banner: $(echo "$out" | head -1)"
echo "$out" | grep -q 'NOW RUNNING holder1' || fail "status holder line: $out"
echo "$out" | grep -q "pid $(holder_pid)" || fail "status shows no holder pid: $out"
echo "$out" | grep 'command:' | grep -q 'job.sh holder1 hold' || fail "status shows no holder command: $out"
order=$(echo "$out" | awk '/^  [0-9]+ +[0-9]{10}/ { printf "%s ", $3 }')
[ "$order" = "interactive script script engine " ] || fail "status serve order was '$order', expected 'interactive script script engine'"
agents=$(echo "$out" | awk '/^  [0-9]+ +[0-9]{10}/ { printf "%s ", $4 }')
[ "$agents" = "show1 w1 w2 eng1 " ] || fail "status agents were '$agents', expected 'show1 w1 w2 eng1'"
echo "$out" | grep -q 'estimate' || fail "status shows no labelled estimate: $out"
drop_fake_i() { kill -9 "$IPID" 2>/dev/null; rm -rf "$I1"; kill -9 "$EPID" 2>/dev/null; rm -rf "$E1"; }
drop_fake_i
release holder1
wait

# 1b. ETA heuristics: a filtered run is a few minutes, a full suite is ~47 / ~65, a hold script is summed, else unknown.
settle 1b
cat > "$T/hold-sums.sh" <<'EOF'
#!/bin/bash
# avgen_tests in a comment does not count
./build/release/tests/avgen_render_tests "[water]"
./build/release/tests/avgen_tests
./build/release/tests/avgen_render_tests
sleep 1000
EOF
chmod +x "$T/hold-sums.sh"
AVGEN_AGENT=est0 /bin/bash "$SCRIPT" "$T/job.sh" est0 hold &
wait_for '[ -s "$LOCK/pid" ]' 20 || fail "est0 never took the lock"
AVGEN_AGENT=est1 /bin/bash "$SCRIPT" /bin/sleep 600 & e1=$!; arrive est1   # unknown
AVGEN_AGENT=est2 /bin/bash "$SCRIPT" "$T/hold-sums.sh" & e2=$!; arrive est2 # 3 + 47 + 65 = 115
out=$("$TOOL" status)
echo "$out" | grep -E 'est1' | grep -q unknown || fail "an unknown command was not 'unknown': $out"
echo "$out" | grep -E 'est2' | grep -q '~115 min' || fail "the hold script was not summed to ~115 min: $out"
kill "$e1" "$e2" 2>/dev/null
release est0
wait
settle 1c
# the estimator itself, on command lines of the real binaries
cat > "$T/est.py" <<EOF
import importlib.machinery, importlib.util, sys
l = importlib.machinery.SourceFileLoader("q", "$TOOL"); s = importlib.util.spec_from_loader("q", l); m = importlib.util.module_from_spec(s); l.exec_module(m)
for c in ["./build/release/tests/avgen_tests", "./build/release/tests/avgen_render_tests", "./build/release/tests/avgen_tests [water]", "./b/avgen_render_tests \"a case name\"", "./b/avgen --render x.json"]:
    print(m.estimate_tokens(c.split()))
EOF
est=$(python3 -I "$T/est.py" | tr '\n' ' ')
[ "$est" = "47 65 3 3 None " ] || fail "estimates were '$est', expected '47 65 3 3 None'"
# a hold script that also renders, profiles or loops is "unknown", never just the sum of its test runs (an R5 gate of
# renders read "~12 min" and held the GPU for nearly two hours); the priced part is kept as a floor
cat > "$T/hold-renders.sh" <<'EOS'
#!/bin/bash
runhead(){ ( cd /x && ./build/release/src/avgen "$@" ); }
tools/gate/run-binary.sh l.log build/release/tests/avgen_render_tests "[adr2393]~[.]"
runhead --headless --project p.json --render out --range 1:2
EOS
cat > "$T/hold-loop.sh" <<'EOS'
#!/bin/bash
for tag in a b c; do
  build/release/tests/avgen_tests "[$tag]"
done
EOS
cat > "$T/hold-gate.sh" <<'EOS'
#!/bin/bash
tools/gate/cpu-suite.sh locked build/release/tests/avgen_tests out/cpu
tools/gate/gpu-suite.sh build/release/tests/avgen_render_tests out/gpu
EOS
cat > "$T/est2.py" <<EOS
import importlib.machinery, importlib.util, sys
l = importlib.machinery.SourceFileLoader("q", "$TOOL"); s = importlib.util.spec_from_loader("q", l); m = importlib.util.module_from_spec(s); l.exec_module(m)
for p in ["$T/hold-renders.sh", "$T/hold-loop.sh", "$T/hold-gate.sh", "$T/hold-sums.sh"]:
    print(m.estimate_script(p), m.estimate_floor([p]))
EOS
est=$(python3 -I "$T/est2.py" | tr '\n' ' ')
[ "$est" = "None 3 None 3 68 68 115 115 " ] || fail "script estimates were '$est', expected 'None 3 None 3 68 68 115 115'"

# 2. pause waits for the holder, then holds; queued waiters do not run while paused; resume continues the queue in order.
settle 2
AVGEN_AGENT=h /bin/bash "$SCRIPT" "$T/job.sh" h hold &
wait_for '[ -s "$LOCK/pid" ]' 20 || fail "h never took the lock (pause case)"
AVGEN_AGENT=w1 /bin/bash "$SCRIPT" "$T/job.sh" w1 0.2 & arrive w1
AVGEN_AGENT=w2 /bin/bash "$SCRIPT" "$T/job.sh" w2 0.2 & arrive w2
hpid=$(holder_pid)
"$TOOL" pause >/dev/null
[ -f "$STATE" ] || fail "pause wrote no state file"
opid=$(python3 -I -c "import json,sys; print(json.load(open(sys.argv[1]))['holder_pid'])" "$STATE")
wait_for 'ls "$QUEUE" | grep -qE "^[0-9]{10}\.i$"' 10 || fail "pause took no .i ticket: $(ls "$QUEUE")"
[ "$(holder_pid)" = "$hpid" ] || fail "pause pre-empted the running holder"
[ "$(pstate "$hpid")" != "T" ] || fail "pause froze the holder"
"$TOOL" status | head -1 | grep -q 'PAUSE REQUESTED' || fail "status before the holder finished: $("$TOOL" status | head -1)"
ps -o command= -p "$opid" | grep -q avgen || fail "the pause holder's command line has no 'avgen' (its .i ticket would not count)"
sleep 0.5
release h
wait_for '[ "$(holder_pid)" = "$opid" ]' 20 || fail "the owner pause never took the lock after the holder finished"
grep -q 'end h' "$T/log" || fail "the holder did not finish naturally"
sleep 1.5
grep -qE 'start w[12]' "$T/log" && fail "a queued waiter ran while the GPU was paused: $(tr '\n' ',' < "$T/log")"
out=$("$TOOL" status)
echo "$out" | head -1 | grep -q 'PAUSED  by owner' || fail "status while paused: $(echo "$out" | head -1)"
[ "$(echo "$out" | grep -cE '^  [0-9]+ +[0-9]{10} +script')" = 2 ] || fail "paused status does not list the two waiting jobs: $out"
"$TOOL" pause | grep -q 'already paused' || fail "a second pause was not recognised"
"$TOOL" resume >/dev/null
wait_for 'grep -q "end w2" "$T/log"' 30 || fail "the queue did not continue after resume: $(tr '\n' ',' < "$T/log")"
wait
[ "$(starts)" = "h w1 w2 " ] || fail "order after resume was '$(starts)', expected 'h w1 w2'"
grep -q OVERLAP "$T/log" && fail "two jobs held the GPU at once (pause case)"
[ ! -f "$STATE" ] || fail "resume left the state file"
kill -0 "$opid" 2>/dev/null && fail "resume left the holder process running"
[ -z "$(ls "$QUEUE" 2>/dev/null)" ] || fail "tickets left behind after resume: $(ls "$QUEUE")"
grep -q 'action=resume' "$ACTIONS" || fail "resume was not logged: $(cat "$ACTIONS" 2>/dev/null)"

# 2b. pause on a free GPU holds it at once; the holder frees the lock on resume and removes only its own.
settle 2b
"$TOOL" pause >/dev/null
wait_for '[ -s "$LOCK/pid" ]' 10 || fail "pause on a free GPU did not take the lock"
"$TOOL" status | head -1 | grep -q 'PAUSED  by owner' || fail "status of a held free-GPU pause: $("$TOOL" status | head -1)"
"$TOOL" resume >/dev/null
[ -d "$LOCK" ] && fail "resume left the lock behind"

# 3. force-pause: the holder's whole tree is stopped (state T), logged, and resume continues it.
settle 3
AVGEN_AGENT=fp /bin/bash "$SCRIPT" "$T/job.sh" fp hold &
wait_for '[ -s "$LOCK/pid" ] && grep -q "start fp" "$T/log"' 20 || fail "fp never started"
AVGEN_AGENT=after /bin/bash "$SCRIPT" "$T/job.sh" after 0.2 & arrive after
wrapper=$(holder_pid)
child=$(pgrep -P "$wrapper" | head -1)
fpout=$("$TOOL" force-pause)
echo "$fpout" | grep -q 'WARNING' || fail "force-pause printed no warning"
echo "$fpout" | grep -q 'not evidence' || fail "the warning does not say the results are not evidence"
wait_for '[ "$(pstate "$wrapper")" = "T" ]' 5 || fail "the wrapper is not stopped: state '$(pstate "$wrapper")'"
[ -n "$child" ] && { wait_for '[ "$(pstate "$child")" = "T" ]' 5 || fail "the holder's child is not stopped: state '$(pstate "$child")'"; }
grep -q "action=force-pause.*agent=fp" "$ACTIONS" || fail "force-pause was not logged with the agent: $(cat "$ACTIONS" 2>/dev/null)"
grep -q "$wrapper" "$ACTIONS" || fail "the log does not name the stopped pid $wrapper"
grep -q "$wrapper" "$STATE" || fail "the state file does not record the stopped pid"
"$TOOL" status | head -1 | grep -q 'FORCE-PAUSED' || fail "status of a force-pause: $("$TOOL" status | head -1)"
"$TOOL" status | grep -q 'FROZEN' || fail "status does not show the holder frozen"
release fp
sleep 1
grep -q 'end fp' "$T/log" && fail "the frozen holder finished"
"$TOOL" resume >/dev/null
wait_for 'grep -q "end after" "$T/log"' 30 || fail "the frozen job did not continue and hand on: $(tr '\n' ',' < "$T/log")"
wait
[ "$(starts)" = "fp after " ] || fail "order after force-pause was '$(starts)', expected 'fp after'"
grep -q OVERLAP "$T/log" && fail "two jobs held the GPU at once (force-pause case)"
grep -q 'action=resume' "$ACTIONS" || fail "resume (after force-pause) was not logged"

# 4. kill holder: the confirmation is honoured, the binary dies first, the lock is released, the next waiter runs.
settle 4
AVGEN_AGENT=doomed /bin/bash "$SCRIPT" "$T/job.sh" doomed hold &
wait_for '[ -s "$LOCK/pid" ] && grep -q "start doomed" "$T/log"' 20 || fail "doomed never started"
AVGEN_AGENT=next /bin/bash "$SCRIPT" "$T/job.sh" next 0.2 & arrive next
wrapper=$(holder_pid); child=$(pgrep -P "$wrapper" | head -1)
echo n | "$TOOL" kill holder >/dev/null
kill -0 "$wrapper" 2>/dev/null || fail "kill went ahead after the answer 'n'"
kill -0 "$wrapper" 2>/dev/null && { "$TOOL" kill holder --yes >/dev/null; }
wait_for '! kill -0 "$wrapper" 2>/dev/null' 10 || fail "the holder's wrapper survived the kill"
[ -n "$child" ] && { kill -0 "$child" 2>/dev/null && fail "the holder's binary (pid $child) survived the kill"; }
wait_for 'grep -q "end next" "$T/log"' 30 || fail "the lock was not released: the next waiter never ran"
wait 2>/dev/null
grep -q 'end doomed' "$T/log" && fail "the killed job finished"
grep -q 'action=kill-holder.*agent=doomed' "$ACTIONS" || fail "kill was not logged: $(cat "$ACTIONS" 2>/dev/null)"
[ -d "$LOCK" ] && fail "the lock was left behind"

# 4b. kill holder when the holder is frozen: a stopped process must still die.
settle 4b
AVGEN_AGENT=frozen /bin/bash "$SCRIPT" "$T/job.sh" frozen hold &
wait_for '[ -s "$LOCK/pid" ] && grep -q "start frozen" "$T/log"' 20 || fail "frozen never started"
wrapper=$(holder_pid); child=$(pgrep -P "$wrapper" | head -1)
"$TOOL" force-pause >/dev/null
"$TOOL" kill holder --yes >/dev/null
wait_for '! kill -0 "$wrapper" 2>/dev/null' 10 || fail "a frozen holder survived the kill"
[ -n "$child" ] && kill -0 "$child" 2>/dev/null && fail "a frozen holder's binary survived the kill"
"$TOOL" resume >/dev/null
wait 2>/dev/null

# 5. kill waiter: the job dies, its ticket is pruned, the waiter behind it still runs, the holder is untouched.
settle 5
AVGEN_AGENT=h5 /bin/bash "$SCRIPT" "$T/job.sh" h5 hold &
wait_for '[ -s "$LOCK/pid" ]' 20 || fail "h5 never took the lock"
AVGEN_AGENT=victim /bin/bash "$SCRIPT" "$T/job.sh" victim 0.2 & victim=$!
arrive victim
AVGEN_AGENT=behind /bin/bash "$SCRIPT" "$T/job.sh" behind 0.2 & arrive behind
vt=$(ls "$QUEUE" | head -1)
[ "$(cat "$QUEUE/$vt/holder")" = victim ] || fail "the first ticket is not the victim's"
n=$((10#${vt%%.*}))
"$TOOL" kill "$n" --yes >/dev/null
wait_for '! kill -0 "$victim" 2>/dev/null' 10 || fail "the killed waiter is still alive"
[ -e "$QUEUE/$vt" ] && fail "the killed waiter's ticket was not pruned"
kill -0 "$(holder_pid)" 2>/dev/null || fail "killing a waiter touched the holder"
release h5
wait_for 'grep -q "end behind" "$T/log"' 30 || fail "the waiter behind the killed one never ran"
wait 2>/dev/null
grep -q 'start victim' "$T/log" && fail "the killed waiter ran"
grep -q 'action=kill-waiter.*agent=victim' "$ACTIONS" || fail "kill-waiter was not logged"
# ... and it refuses what is not in the lock or queue.
settle 5b
sleep 60 & stranger=$!
"$TOOL" kill "$stranger" --yes >/dev/null 2>&1 && fail "kill accepted a pid that is not in the lock or queue"
kill -0 "$stranger" 2>/dev/null || fail "kill touched a stranger"
kill "$stranger" 2>/dev/null; wait "$stranger" 2>/dev/null

# 6. an old-format waiter and the C++ lock's tickets coexist with an owner pause: nothing starts while it holds, then
#    everything runs, never two at once.
settle 6
if [ -x "$PROBE" ]; then
    probe() { "$PROBE" "$1" "$2" 100 "$T/job.sh" "$2" "$3"; }
    AVGEN_AGENT=h6 /bin/bash "$SCRIPT" "$T/job.sh" h6 hold &
    wait_for '[ -s "$LOCK/pid" ]' 20 || fail "h6 never took the lock"
    "$TOOL" pause >/dev/null
    wait_for 'ls "$QUEUE" | grep -qE "^[0-9]{10}\.i$"' 10 || fail "no owner-pause ticket (coexist case)"
    probe interactive show 0.3 & arrive show
    probe normal eng 0.3 & arrive eng
    AVGEN_AGENT=new1 /bin/bash "$SCRIPT" "$T/job.sh" new1 0.3 & arrive new1
    out=$("$TOOL" status)
    kinds=$(echo "$out" | awk '/^  [0-9]+ +[0-9]{10}/ { printf "%s ", $3 }')
    case "$kinds" in "owner pause interactive "*|"owner interactive "*) ;; *) fail "status kinds were '$kinds' (owner pause, then the show first)";; esac
    echo "$out" | grep -qE '[0-9]{10}\.e +engine' || fail "status shows no engine ticket: $out"
    echo "$out" | grep -qE '[0-9]{10}\.i +interactive' || fail "status shows no interactive ticket: $out"
    release h6
    wait_for '[ "$(holder_pid)" = "$(python3 -I -c "import json,sys; print(json.load(open(sys.argv[1]))[\"holder_pid\"])" "$STATE")" ]' 20 || fail "the owner pause did not take the lock"
    # An old script copy ignores .e/.i tickets and races by mkdir. Started BEFORE the hand-over it can win the instant the
    # holder releases (ADR-2392, "Consequences"), so it joins only now, while the owner pause holds the lock.
    AVGEN_AGENT=old1 /bin/bash "$PHASE1" "$T/job.sh" old1 0.3 &
    sleep 1.5
    [ "$(starts)" = "h6 " ] || fail "something ran while the owner pause held the GPU: '$(starts)'"
    "$TOOL" resume >/dev/null
    wait_for '[ "$(grep -c "^end" "$T/log")" -ge 5 ]' 60 || fail "not every job ran after resume: $(tr '\n' ',' < "$T/log")"
    wait
    grep -q OVERLAP "$T/log" && fail "two jobs held the GPU at once (coexist case)"
    [ -z "$(ls "$QUEUE" 2>/dev/null)" ] || fail "tickets left behind (coexist case): $(ls "$QUEUE")"
else
    echo "SKIP: check 6 (no avgen_gpulock_probe at '$PROBE'; build the tests, or set AVGEN_GPULOCK_PROBE)"
fi

# 7. the old-format waiter alone (the frozen phase-1 copy) behind an owner pause: it waits, then runs.
settle 7
"$TOOL" pause >/dev/null
wait_for '[ -s "$LOCK/pid" ]' 10 || fail "pause on a free GPU did not hold (phase-1 case)"
AVGEN_AGENT=old2 /bin/bash "$PHASE1" "$T/job.sh" old2 0.2 &
sleep 1.5
grep -q 'start old2' "$T/log" && fail "an old-format waiter ran while the GPU was paused"
"$TOOL" status | grep -q 'PAUSED  by owner' || fail "status of a pause with an old-format waiter"
"$TOOL" resume >/dev/null
wait_for 'grep -q "end old2" "$T/log"' 30 || fail "the old-format waiter never ran after resume"
wait

if [ "$FAILS" -eq 0 ]; then echo "gpu queue tool: all checks passed"; exit 0; fi
echo "gpu queue tool: $FAILS check(s) failed"; exit 1
