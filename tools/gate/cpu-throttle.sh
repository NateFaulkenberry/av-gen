#!/bin/bash
# Sourced by tools/gate/cpu-suite.sh before an `unlocked` run (ADR-2390, amendment 2026-12-07). Two rules:
#   1. at most AVGEN_CPU_SUITE_SLOTS (default 2) unlocked suites run at once, machine-wide;
#   2. a run that has its slot waits while the 1-minute load average is above AVGEN_CPU_LOAD_MAX (default: the core count).
# Why: on 2026-12-07 a dozen agents ran sharded suites and builds together (load 76-135 on 12 cores); wall-clock tests
# failed that pass alone, and every run took about twice as long. An overloaded machine does not finish more work.
#
# A slot is a directory made with mkdir (atomic) holding the owner's pid; a dead owner's slot is reclaimed. A run that
# has waited AVGEN_CPU_WAIT_MAX_MIN (default 60) minutes for the load goes ahead anyway and says so in its log, so a
# busy machine delays a gate but never starves it. AVGEN_CPU_THROTTLE=0 turns both rules off.
#
#   cpu_throttle_acquire    blocks until it holds a slot and the load is under the limit; sets CPU_THROTTLE_SLOT
#   cpu_throttle_release    frees the slot (idempotent); cpu-suite.sh calls it from its EXIT trap

CPU_THROTTLE_SLOT=""

_cpu_throttle_load() { sysctl -n vm.loadavg 2>/dev/null | tr -d '{}' | awk '{print $1}'; }

_cpu_throttle_claim() {   # $1 = slot directory; returns 0 when this process now owns it
    local d="$1" p age
    if mkdir "$d" 2>/dev/null; then echo "$$" >"$d/pid"; return 0; fi
    p="$(cat "$d/pid" 2>/dev/null)"
    if [ -n "$p" ]; then
        kill -0 "$p" 2>/dev/null && return 1
    else
        # No pid yet: either the owner is between its mkdir and its echo, or it died there. Give it 30 s.
        age=$(( $(date +%s) - $(stat -f %m "$d" 2>/dev/null || echo 0) ))
        [ "$age" -lt 30 ] && return 1
    fi
    rm -rf "$d"
    if mkdir "$d" 2>/dev/null; then echo "$$" >"$d/pid"; return 0; fi
    return 1
}

cpu_throttle_acquire() {
    [ "${AVGEN_CPU_THROTTLE:-1}" = 0 ] && { echo "cpu-throttle: off (AVGEN_CPU_THROTTLE=0)"; return 0; }
    local slots="${AVGEN_CPU_SUITE_SLOTS:-2}"
    local max="${AVGEN_CPU_LOAD_MAX:-$(sysctl -n hw.ncpu 2>/dev/null || echo 8)}"
    local base="${AVGEN_CPU_SLOT_DIR:-/tmp/avgen-cpu-slots}"
    local poll="${AVGEN_CPU_THROTTLE_POLL:-20}"
    local wait_max=$(( ${AVGEN_CPU_WAIT_MAX_MIN:-60} * 60 ))
    local start i load said=0
    mkdir -p "$base"
    start=$(date +%s)
    while [ -z "$CPU_THROTTLE_SLOT" ]; do
        for ((i = 0; i < slots; i++)); do
            if _cpu_throttle_claim "$base/slot$i"; then CPU_THROTTLE_SLOT="$base/slot$i"; break; fi
        done
        if [ -z "$CPU_THROTTLE_SLOT" ]; then
            [ "$said" = 0 ] && { echo "cpu-throttle: $slots unlocked suites already running; waiting for a slot"; said=1; }
            sleep "$poll"
        fi
    done
    echo "cpu-throttle: slot $(basename "$CPU_THROTTLE_SLOT") after $(( $(date +%s) - start )) s"
    start=$(date +%s); said=0
    while :; do
        load="$(_cpu_throttle_load)"
        [ -z "$load" ] && break
        awk -v l="$load" -v m="$max" 'BEGIN { exit !(l <= m) }' && break
        if [ $(( $(date +%s) - start )) -ge "$wait_max" ]; then
            echo "cpu-throttle: WARNING load $load still above $max after $(( wait_max / 60 )) min; running anyway." \
                 "Wall-clock failures in this run may be load, not code: re-run them alone before believing them."
            return 0
        fi
        [ "$said" = 0 ] && { echo "cpu-throttle: load $load is above $max; waiting"; said=1; }
        sleep "$poll"
    done
    echo "cpu-throttle: load ${load:-?} (limit $max); starting after $(( $(date +%s) - start )) s"
    return 0
}

cpu_throttle_release() {
    if [ -n "$CPU_THROTTLE_SLOT" ] && [ "$(cat "$CPU_THROTTLE_SLOT/pid" 2>/dev/null)" = "$$" ]; then
        rm -rf "$CPU_THROTTLE_SLOT"
    fi
    CPU_THROTTLE_SLOT=""
}
