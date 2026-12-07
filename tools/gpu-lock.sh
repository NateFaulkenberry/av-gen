#!/bin/bash
# One GPU, several agents. Serialises anything that touches it.
#
# Two agents running GPU work at once do not go faster -- they contend for one device -- and they
# corrupt each other's results: measured on 2026-09-13, two concurrent test binaries produced 145
# differing channels between two draws of one FrameTime plus four checkpoint mismatches, in runs that
# were individually clean. A GPU result taken without this lock is not evidence.
#
#   tools/gpu-lock.sh ./build/release/tests/avgen_render_tests "[water]"
#   tools/gpu-lock.sh ./build/release/src/avgen --headless --frames 120 ...
#
# BEFORE YOU READ THE RESULT: docs/testing.md, "Forty-five ways a green suite has lied".
#
# It is here because it is not findable from anywhere else. Two agents in one night each
# walked into a hazard that section already described accurately -- one of them by name,
# naming the exact test file -- and neither knew the document existed. This is the one file
# every agent doing GPU work reads the top of, so the pointer lives here.
#
# THE ONE SENTENCE, and it is narrower than "read the exit code":
#
#     Read the exit code the BINARY returned, not the one the tooling reports about it.
#
# This file is a wrapper. Its exit status is a report ABOUT your run and has been wrong in
# both directions in one session -- failure reported for a process that was still alive and
# holding this lock, success reported for a run whose own summary said `1 failed`. Capture
# `$?` immediately after the binary, in the same shell, and read it TOGETHER with the
# summary: an exit code with no summary is a crash, a summary that disagrees with the exit
# code is a tooling fault, and neither is a pass.
#
# WHAT STILL NEEDS THIS LOCK, AND WHAT NO LONGER DOES (ADR-2390, 2026-12-07). Under it: the GPU suite
# (`avgen_render_tests`), anything that renders, and the CPU cases tagged `[needs-lock]` -- 74 of 5,335: the video writer
# (CoreVideo/AVFoundation), the `[device]` cases (CoreAudio, CoreMIDI), and the `[performance]`/`[perf]` cases and four
# others that assert a wall-clock budget. Outside it: the other 5,261 cases (`tools/gate/cpu-suite.sh unlocked`, niced,
# in 4 shards, each shard with a SHORT TMPDIR under /tmp -- the control-plane cases bind a unix socket under it and
# sun_path is 104 bytes). Why the whole CPU suite was once in the lock: on 2026-09-21, run concurrently, `avgen_tests`
# died with SIGTRAP inside CVPixelBufferPoolCreatePixelBuffer (the video-writer case) and the render suite reported a
# DETERMINISM failure -- one trial each way, mechanism never established. The 2026-12-06 control trial (docs/testing.md
# 29, ADR-2390) ran the 101 GPU determinism cases and the Liminal/Cel/ARL md5s alone and again beside the untagged CPU
# suite: identical assertions, results and hashes. `avgen_tests` links no Metal, Dawn or wgpu symbol at all. If a GPU
# result is ever different beside an unlocked CPU run, put the CPU suite back in the lock and say so in entry 29.
# The queue and the lock directory are unchanged: the unlocked lane never takes a ticket, so every copy of this script
# queues against every other exactly as before (tests/tools/test_gpu_lock_interop.sh).
#
# AND THE INPUTS ARE LIVE. `ShaderLibrary` loads `.wgsl` from the SOURCE TREE when a case asks
# for a module, so editing a shader while a suite is running mixes two versions into one run --
# which comes back green and means nothing. Same for scenes and assets. A C++ edit is harmless
# (the binary is linked); anything read from disk is not. docs/testing.md entry 25.
#
# Doing that is load-bearing wherever it already happens, and is written down almost
# nowhere -- a later cleanup that wraps an invocation "for consistency" removes the only
# reason the result can be trusted, silently. That is why this paragraph is here and not
# only one link away.
#
# The rest, for families A and B. Not
# the summary, not a `grep -c FAILED`, and never a pipeline's `$?` -- that is the last
# command's, usually `grep`, and grep is delighted to find nothing. A crashed run prints no
# verdict line at all, so a failure grep reports success on it.
#
# Family C the exit code CANNOT catch: the run is honest, exit 0 is correct, and the
# thing you measured is not the thing you meant -- a filter that excluded nothing, a
# census that matched the wrong noun, a probe aimed where the knob does nothing. Check
# what your scan MATCHED, not just how many. An expected number is the one to verify.
#
# NEVER EDIT THIS FILE WHILE ANY INSTANCE OF IT IS RUNNING. bash reads a script
# incrementally from a byte offset, so inserting even a COMMENT shifts every byte below
# it and a running instance resumes mid-token. That wedged this lock for twenty minutes
# on 2026-09-20: a corrupted instance won the `mkdir` and died before writing `pid`,
# leaving an ownerless directory that the stale-reclaim below cannot see, because its
# own test is `[ -f "$LOCK/pid" ]`. Land changes here only when the lock is free and
# `ps -Ao pid,args | grep gpu-lock` is empty.
#
# And if you kill a run: `trap` only fires for the process that installed it. Signalling
# this wrapper leaves the test binary alive and this lock held, which is invisible from
# both ends. Check `pgrep -fl avgen_render_tests` and the lock's `pid` file afterwards.
#
# `mkdir` is atomic on every filesystem here, which `[ -e ]` plus `touch` is not.
#
# A REPLACEMENT BY RENAME IS NOT AN EDIT. `mv new gpu-lock.sh` gives the path a new inode; a running
# instance keeps reading the old one to the end. Install changes that way, never by editing in place.
#
# FIRST COME, FIRST SERVED (2026-11-28). The lock alone is a race: when it frees, whichever waiter polls
# next wins, so arrival order meant nothing -- a gate queued at 07:13 waited over six hours while later
# jobs ran, and two 15-minute checks lost the race for 2.5 and 4.5 hours. So a waiter now takes a numbered
# TICKET in `${TMPDIR:-/tmp}/avgen-gpu.queue/` on arrival and tries the lock only while its ticket is the
# lowest live one. The lock directory itself is unchanged and still the only mutex, so a waiter running an
# older copy of this script, and the engine's own C++ lock (src/api/gpu_lock.cpp: render jobs, `avgen
# serve`, shows), still interoperate: they can win a race against the head of the queue, never share the
# GPU with it. A ticket whose pid is dead is pruned by whoever finds it; a ticket with no pid is pruned
# once older than the same grace as an ownerless lock. `tools/gpu-lock.sh --status` prints the holder
# and the queue in order. Tested by tests/tools/test_gpu_lock_queue.sh ([gpulock] in the CPU suite).
#
# THE ENGINE'S LOCK QUEUES TOO, AND A SHOW IS THE ONE INTERACTIVE LANE (2026-11-29, ADR-2300). The C++ lock takes
# tickets named `NNNNNNNNNN.e` (engine: render jobs, `--render`, `--hybrid`) and `NNNNNNNNNN.i` (interactive: a Studio
# show's hold, and nothing else), numbered in the one space every kind shares. Head is the lowest live `.i` ticket,
# else the lowest live plain or `.e` one: a show is served next after the holder, ahead of queued suites, and never
# pre-empts the holder. A `.e`/`.i` ticket is live while its pid is alive and its command line contains `avgen`; a plain
# one, as before, while its pid is a `gpu-lock` process. A copy of this script from before this change ignores the
# suffixed names (its filter is `^[0-9]{10}$`), so against it the engine races exactly as it did, and the mutex is the
# same `mkdir` either way. `--status` marks them `engine` and `interactive`.
#
# THE PID IS WRITTEN WHOLE, AND A HOLDER RELEASES ONLY ITS OWN LOCK. On 2026-09-27 at 13:00:24
# a waiter read `pid` in the instant between `echo` creating the file and filling it, took
# `kill -0 ""` for a dead holder, and reclaimed a live lock. Every holder's trap then removed
# whatever lock was there, so each job that ended let the next waiter in beside a job still
# running, for as long as the queue lasted. A 4K cost measurement was taken on a shared GPU
# before anyone noticed. So the pid now arrives by `mv`, a pid-less lock is reclaimed only once
# it has been ownerless for longer than any writer takes (the 2026-09-20 wedge above), and the
# trap removes the lock only while its `pid` is still this process's.
set -uo pipefail

LOCK="${TMPDIR:-/tmp}/avgen-gpu.lock"
WAITED=0
MAX_WAIT="${AVGEN_GPU_LOCK_TIMEOUT:-3600}"

UNOWNED_GRACE=30
POLL="${AVGEN_GPU_LOCK_POLL:-5}"
POLLS_PER_5S=$(awk -v p="$POLL" 'BEGIN { n = int(5 / p + 0.5); print (n < 1 ? 1 : n) }')
POLLS=0
QUEUE="${TMPDIR:-/tmp}/avgen-gpu.queue"

# Every ticket of every kind, in number order: plain NNNNNNNNNN (this script's), NNNNNNNNNN.e and NNNNNNNNNN.i (the
# engine's lock, src/api/gpu_lock.cpp). C collation, so a plain ticket sorts before a suffixed one of its number.
tickets() { ls "$QUEUE" 2>/dev/null | grep -E '^[0-9]{10}(\.[ei])?$' | LC_ALL=C sort; }

# A ticket's pid is live only while it is still what the ticket says it is -- a gpu-lock.sh for a plain ticket, an
# avgen binary for `.e`/`.i` -- so a recycled pid must not stall the queue.
# (No `ps | grep -q` here: under pipefail, grep's early exit SIGPIPEs ps and the pipeline reports false.)
ticket_alive() { # ticket-name pid
    kill -0 "$2" 2>/dev/null || return 1
    local cmd
    cmd=$(ps -o command= -p "$2" 2>/dev/null)
    case "$1" in
        *.e|*.i) case "$cmd" in *avgen*) return 0 ;; esac ;;
        *) case "$cmd" in *gpu-lock*) return 0 ;; esac ;;
    esac
    return 1
}

if [ "${1:-}" = "--status" ]; then
    now=$(date +%s)
    if [ -d "$LOCK" ]; then
        since=$(stat -f %m "$LOCK" 2>/dev/null || echo "$now")
        echo "held by $(cat "$LOCK/holder" 2>/dev/null || echo '?') (pid $(cat "$LOCK/pid" 2>/dev/null || echo '?'), $(( (now - since) / 60 )) min)"
    else
        echo "free"
    fi
    # In the order they are served: interactive tickets first, then plain and engine ones by number.
    for t in $(tickets | grep -E '\.i$') $(tickets | grep -vE '\.i$'); do
        tp=$(cat "$QUEUE/$t/pid" 2>/dev/null)
        ts=$(cat "$QUEUE/$t/since" 2>/dev/null || echo "$now")
        state=waiting
        if [ -n "$tp" ]; then
            ticket_alive "$t" "$tp" || state=dead
        fi
        case "$t" in *.e) kind=", engine" ;; *.i) kind=", interactive" ;; *) kind="" ;; esac
        echo "  #$((10#${t%%.*})) $(cat "$QUEUE/$t/holder" 2>/dev/null || echo '?') (pid ${tp:-?}, $(( (now - ts) / 60 )) min, $state$kind)"
    done
    exit 0
fi

# The ticket: the next number above every ticket of every kind, made with `mkdir` (atomic), its pid arriving whole.
# ADR-2325: the mkdir IS the claim. TICKET is set the moment it succeeds, before the pid is written, and the traps are
# already in place, so a waiter stopped by INT or TERM in between still removes its own (pid-less) ticket -- the
# directory is ours by construction -- instead of leaving it to stall the queue for UNOWNED_GRACE. A ticket is dropped
# while its pid is ours or still absent; one naming another pid is not ours. (A kill -9 in that window runs no trap:
# that ticket is still pruned after the grace, as before.)
TICKET=""
drop_ticket() {
    [ -n "${TICKET:-}" ] || return 0
    local p
    p=$(cat "$TICKET/pid" 2>/dev/null)
    if [ -z "$p" ] || [ "$p" = "$$" ]; then rm -rf "$TICKET"; fi
    TICKET=""
}
trap 'drop_ticket' EXIT
trap 'drop_ticket; exit 130' INT
trap 'drop_ticket; exit 143' TERM
mkdir -p "$QUEUE" 2>/dev/null
last=$(tickets | tail -1)
last=${last%%.*}
n=$(( ${last:+10#$last} + 1 ))
while :; do
    claim="$QUEUE/$(printf '%010d' "$n")"
    if [ ! -e "$claim.e" ] && [ ! -e "$claim.i" ] && mkdir "$claim" 2>/dev/null; then
        TICKET="$claim"
        break
    fi
    n=$((n + 1))
done
# Test hook (tests/tools/test_gpu_lock_queue.sh only): hold between the claim and the pid while the named file exists.
if [ -n "${AVGEN_GPU_LOCK_TEST_CLAIM_PAUSE:-}" ]; then
    : > "$TICKET/.claimed"
    while [ -e "$AVGEN_GPU_LOCK_TEST_CLAIM_PAUSE" ]; do sleep 0.05; done
fi
echo "${AVGEN_AGENT:-$(basename "$PWD")}" > "$TICKET/holder"
date +%s > "$TICKET/since"
echo $$ > "$TICKET/pid.$$" && mv "$TICKET/pid.$$" "$TICKET/pid"

# Who is served next: the lowest live interactive ticket, else the lowest live plain or engine one. Dead, recycled
# and long-ownerless tickets are pruned on the way.
head_ticket() {
    local t tp age first=""
    for t in $(tickets); do
        tp=$(cat "$QUEUE/$t/pid" 2>/dev/null)
        if [ -n "$tp" ]; then
            if ! ticket_alive "$t" "$tp"; then
                [ "$(cat "$QUEUE/$t/pid" 2>/dev/null)" = "$tp" ] && rm -rf "$QUEUE/$t"
                continue
            fi
        elif [ -d "$QUEUE/$t" ]; then
            age=$(( $(date +%s) - $(stat -f %m "$QUEUE/$t" 2>/dev/null || date +%s) ))
            if [ "$age" -gt "$UNOWNED_GRACE" ]; then rm -rf "$QUEUE/$t"; continue; fi
        else
            continue
        fi
        case "$t" in
            *.i) echo "$QUEUE/$t"; return ;;
            *) [ -z "$first" ] && first="$QUEUE/$t" ;;
        esac
    done
    if [ -n "$first" ]; then echo "$first"; fi
}

while [ "$(head_ticket)" != "$TICKET" ] || ! mkdir "$LOCK" 2>/dev/null; do
    holder=$(cat "$LOCK/pid" 2>/dev/null)
    if [ -n "$holder" ]; then
        if ! kill -0 "$holder" 2>/dev/null; then
            # The holder died without releasing. Reclaim rather than wait out the timeout -- the
            # lock that dead pid still owns, not one another waiter has reclaimed since.
            if [ "$(cat "$LOCK/pid" 2>/dev/null)" = "$holder" ]; then
                echo "gpu-lock: stale lock from pid $holder, reclaiming" >&2
                rm -rf "$LOCK"
            fi
            continue
        fi
    elif [ -d "$LOCK" ]; then
        # No pid: a winner between its `mkdir` and its first write, or one that died there.
        # Only time tells them apart.
        age=$(( $(date +%s) - $(stat -f %m "$LOCK" 2>/dev/null || date +%s) ))
        if [ "$age" -gt "$UNOWNED_GRACE" ]; then
            echo "gpu-lock: a lock with no pid for ${age}s, reclaiming" >&2
            rm -rf "$LOCK"
            continue
        fi
    fi
    if [ "$WAITED" -ge "$MAX_WAIT" ]; then
        echo "gpu-lock: timed out after ${MAX_WAIT}s waiting for $LOCK" >&2
        exit 75
    fi
    [ $((WAITED % 60)) -eq 0 ] && [ "$POLLS" -eq 0 ] && echo "gpu-lock: waiting for the GPU (${WAITED}s)..." >&2
    # AVGEN_GPU_LOCK_POLL (seconds, default 5): a waiter that polls every 5 s loses every race to an agent whose next
    # job starts the instant its last one releases, and starves for as long as that agent's batch runs (measured: 40
    # min, 2026-11-04). A short poll takes its turn between jobs. The total wait is still counted in seconds.
    sleep "$POLL"
    POLLS=$(( (POLLS + 1) % POLLS_PER_5S ))
    [ "$POLLS" -eq 0 ] && WAITED=$((WAITED + 5))
done

echo $$ > "$LOCK/pid.$$" && mv "$LOCK/pid.$$" "$LOCK/pid"
echo "${AVGEN_AGENT:-$(basename "$PWD")}" > "$LOCK/holder"
drop_ticket
trap '[ "$(cat "$LOCK/pid" 2>/dev/null)" = "$$" ] && rm -rf "$LOCK"' EXIT INT TERM

"$@"
