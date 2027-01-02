#!/bin/bash
# The owner-facing acceptance demos, driven end to end through AV Gen Studio (ADR-2520): `--ui-script c2demo` (the C2
# multi-agent demo) and `--ui-script journey` (J1 from Home). Each demo is two launches: the demo itself, then a second
# Studio process (AVGEN_DEMO_REOPEN=1) that checks what survives a restart. Windowed: run it INSIDE a GPU-lock hold.
#
#   tools/gpu-lock.sh tools/demo/run-demo.sh --fake both  <out dir>    # the fake claude playing tests/data/studio/*.ai-script.json
#   tools/gpu-lock.sh tools/demo/run-demo.sh --real c2demo <out dir>   # the Claude account Studio is signed in to
#
# --fake: a scratch preferences folder and a scratch HOME under <out>, the fake `claude` (--ai-script) and the fake
#         blender-mcp (which also stands in for Blender), so nothing of the person's is read or written.
# --real: Studio's own preferences (its active Claude account and its Blender settings) and the real HOME; the journey's
#         new project goes in the projects folder Settings names. AVGEN_DEMO_PROVOKE_DECISION=1 (the default here) puts a
#         different model at the C2 project's assets/models/obelisk_body.glb and asks for that name, so the art agent's
#         import has to ask (step 6). Set it to 0 to leave the request as the plan wrote it.
#
# Out: <out>/c2demo/ and <out>/journey/ hold every capture (NN-step.png), <arm>-summary.txt and -reopen-summary.txt, and
# the launch logs; <out>/exits.txt has one line per launch. Exit 0 only when every launch exited 0.
# AVGEN_BUILD (default <repo>/build/release) names the build; AVGEN_DEMO_SIZE (default 1440x900) the window;
# AVGEN_DEMO_AI_SCRIPT (--fake, one arm) another fake script for the arm.
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
MODE="${1:?usage: run-demo.sh --fake|--real c2demo|journey|both OUTDIR}"
ARMS="${2:?usage: run-demo.sh --fake|--real c2demo|journey|both OUTDIR}"
OUT="${3:?usage: run-demo.sh --fake|--real c2demo|journey|both OUTDIR}"
BUILD="${AVGEN_BUILD:-$ROOT/build/release}"
APP="$BUILD/src/avgen"
SIZE="${AVGEN_DEMO_SIZE:-1440x900}"
case "$MODE" in --fake|--real) ;; *) echo "run-demo: the first argument is --fake or --real" >&2; exit 2 ;; esac
case "$ARMS" in c2demo|journey) LIST=("$ARMS") ;; both) LIST=(c2demo journey) ;; *) echo "run-demo: c2demo, journey or both" >&2; exit 2 ;; esac
[ -x "$APP" ] || { echo "run-demo: no $APP (build it first)" >&2; exit 2; }
mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"
# Studio's attach socket and the fake claude's relays bind unix sockets under TMPDIR, and sun_path is 104 bytes: a long
# TMPDIR (a test harness's per-shard folder) leaves Claude unable to connect. A short one of our own, then.
TMPDIR="${TMPDIR:-/tmp}"
if [ "${#TMPDIR}" -gt 40 ]; then
  TMPDIR="$(mktemp -d /tmp/avgen-demo.XXXXXX)"
  export TMPDIR
  trap 'rm -rf "$TMPDIR"' EXIT
fi
: > "$OUT/exits.txt"

ENVV=()
SCRIPT_ARGS=()
if [ "$MODE" = --fake ]; then
  FAKE_CLAUDE="$BUILD/tests/avgen_fake_claude"
  FAKE_BLENDER="$BUILD/tests/avgen_fake_blender_mcp"
  [ -x "$FAKE_CLAUDE" ] && [ -x "$FAKE_BLENDER" ] || { echo "run-demo: build the tests (the fakes) first" >&2; exit 2; }
  rm -rf "$OUT/prefs" "$OUT/home"
  mkdir -p "$OUT/prefs" "$OUT/home/Documents" "$OUT/home/Desktop"
  # The art lane finds Blender and blender-mcp from Settings: both are the fake here.
  printf '{"format":"avgen-settings","version":1,"claude":{"agents":{"blender":"%s","blenderMcp":"%s"}}}\n' "$FAKE_BLENDER" "$FAKE_BLENDER" > "$OUT/prefs/settings.json"
  # The journey's generated music goes where Studio reads a person's files: the (scratch) HOME's Desktop.
  ENVV=(AVGEN_PREFS_DIR="$OUT/prefs" HOME="$OUT/home" AVGEN_FAKE_CLAUDE="$FAKE_CLAUDE"
        AVGEN_DEMO_MUSIC="$OUT/home/Desktop/tide-garden-click.wav")
  FAKE_LOG=1 # each arm's fake claude logs what it was given and answered to <out>/<launch>.fake-claude.jsonl
  PROVOKE=0
else
  PROVOKE="${AVGEN_DEMO_PROVOKE_DECISION:-1}"
fi

launch() { # name, reopen (0|1), then avgen's arguments; the environment is ENVV plus the demo's own
  local name="$1"; local reopen="$2"; shift 2
  local log="$OUT/$name.log"
  local t0=$SECONDS
  rm -f "$OUT/$name.fake-claude.jsonl"
  local extra=()
  [ "${FAKE_LOG:-0}" = 1 ] && extra=(AVGEN_FAKE_CLAUDE_LOG="$OUT/$name.fake-claude.jsonl")
  env ${ENVV[@]+"${ENVV[@]}"} ${extra[@]+"${extra[@]}"} AVGEN_DEMO_PROVOKE_DECISION="$PROVOKE" AVGEN_DEMO_REOPEN="$reopen" "$APP" --size "$SIZE" "$@" > "$log" 2>&1
  local rc=$?
  echo "$name exit $rc ($((SECONDS - t0)) s)" | tee -a "$OUT/exits.txt"
  grep -E "ui-script (c2demo|journey): (step|summary|stopped)" "$log" | sed 's/^.*ui-script/  ui-script/'
  return $rc
}

FAILED=0
for arm in "${LIST[@]}"; do
  D="$OUT/$arm"
  rm -rf "$D"
  mkdir -p "$D"
  if [ "$MODE" = --fake ]; then
    [ "$arm" = c2demo ] && SCRIPT_ARGS=(--ai-script "${AVGEN_DEMO_AI_SCRIPT:-$ROOT/tests/data/studio/c2-demo.ai-script.json}")
    [ "$arm" = journey ] && SCRIPT_ARGS=(--ai-script "${AVGEN_DEMO_AI_SCRIPT:-$ROOT/tests/data/studio/journey.ai-script.json}")
  fi
  if [ "$arm" = c2demo ]; then
    P="$D/project"
    mkdir -p "$P"
    cp "$ROOT/tests/fixtures/response-board/audio-response-lab.json" "$ROOT/tests/fixtures/response-board/audio-response-lab.scene.json" "$P/"
    if [ "$PROVOKE" = 1 ]; then
      mkdir -p "$P/assets/models"
      cp "$ROOT/assets/kenney/grass.glb" "$P/assets/models/obelisk_body.glb" # CC0; any other bytes under the name
    fi
    COMMON=(--project "$P/audio-response-lab.json" --workspace create --ui-script c2demo --demo-out "$D")
  else
    COMMON=(--ui-script journey --demo-out "$D")
  fi
  launch "$arm" 0 "${COMMON[@]}" ${SCRIPT_ARGS[@]+"${SCRIPT_ARGS[@]}"} || FAILED=1
  launch "$arm-reopen" 1 "${COMMON[@]}" ${SCRIPT_ARGS[@]+"${SCRIPT_ARGS[@]}"} || FAILED=1
done
echo "run-demo: $( [ $FAILED = 0 ] && echo "every launch exited 0" || echo "a launch FAILED" ); see $OUT/exits.txt"
exit $FAILED
