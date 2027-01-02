#!/bin/bash
# The Studio E2E suite (ADR-2690..2694; docs/testing.md "Studio E2E"): scripted input that clicks through AV Gen Studio
# as a person does, checks what each interaction actually did, and reports what is broken.
#
#   tools/studio-e2e/run.sh                     # everything (the full suite)
#   tools/studio-e2e/run.sh smoke               # the smoke tests (a few minutes)
#   tools/studio-e2e/run.sh nav                 # one category: startup nav buttons dropdowns menus dialogs overlays
#                                               #   inputs layout project scene assets inspector render edge regress
#   tools/studio-e2e/run.sh nav,regress.notes-pin-click   # any comma list of categories, test ids and tags
#   tools/studio-e2e/run.sh visual              # the screenshot tests, compared with the local baselines
#   tools/studio-e2e/run.sh visual --accept     # take this run's screenshots as the new baselines (never automatic)
#   tools/studio-e2e/run.sh list                # every test, its category and tags (no window)
#
# Options: --out DIR (default build/release/studio-e2e/<timestamp>), --size WxH (default 1440x900).
# AVGEN_BUILD names the build folder (default <repo>/build/release).
# AVGEN_E2E_PROJECT=<project folder or .json> runs the project group on a disposable copy of that project instead of the
# Audio Response Lab fixture (to check the suite against a real project; the original is only read, never written).
#
# Takes the machine's GPU lock itself (tools/gpu-lock.sh), once, for the whole run. Every Studio it starts has a
# scratch HOME, preferences folder, projects and TMPDIR under the output folder, the fake `claude` (never an account),
# and the OS file dialogs answered by the test; nothing of the person's is read or written, and no output device is
# opened. Studio processes: one at Home (startup, project workflows, Home regressions), one started by a package as a
# double click in Finder starts it, and one with a disposable copy of a fixture project (everything else), each only
# when the filter selects a test for it.
#
# Out: report.md (read this), report.json, <group>/report.json, <group>/captures/*.png (FAIL-* on every failure),
# <group>/studio.log, <group>/inventory/*.tsv. Exit 0 when nothing failed (known defects are EXPECTED FAIL, not
# failures; a known defect that passes is UNEXPECTED PASS, which is a failure until its mark is taken off).
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD="${AVGEN_BUILD:-$ROOT/build/release}"
APP="$BUILD/src/avgen"
[ -x "$APP" ] || { echo "studio-e2e: no $APP (build it first)" >&2; exit 2; }

ORIG=("$@")
FILTER="all"
OUT=""
SIZE="${AVGEN_E2E_SIZE:-1440x900}"
VISUAL=0
ACCEPT=0
ARGS=()
while [ $# -gt 0 ]; do
  case "$1" in
    --out) OUT="$2"; shift 2 ;;
    --size) SIZE="$2"; shift 2 ;;
    --accept) ACCEPT=1; shift ;;
    list) exec "$APP" --e2e-list ;;
    visual) FILTER="visual"; VISUAL=1; shift ;;
    -h|--help) sed -n '2,25p' "$0"; exit 0 ;;
    *) FILTER="$1"; shift ;;
  esac
done
[ -n "$OUT" ] || OUT="$BUILD/studio-e2e/$(date +%Y%m%d-%H%M%S)"

# One hold of the GPU lock for the whole run (the Studio windows and their renders are GPU work).
if [ "${STUDIO_E2E_LOCKED:-0}" != 1 ]; then
  exec env STUDIO_E2E_LOCKED=1 AVGEN_AGENT="${AVGEN_AGENT:-studio-e2e}" AVGEN_GPU_LOCK_TIMEOUT="${AVGEN_GPU_LOCK_TIMEOUT:-86400}" \
    "$ROOT/tools/gpu-lock.sh" "$0" ${ORIG[@]+"${ORIG[@]}"} --out "$OUT"
fi

mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"
# Studio's attach socket and the fake claude's relays bind unix sockets under TMPDIR (sun_path is 104 bytes).
E2E_TMP="$(mktemp -d /tmp/avgen-e2e.XXXXXX)"
trap 'rm -rf "$E2E_TMP"' EXIT

FAKE_CLAUDE="$BUILD/tests/avgen_fake_claude"
FAKE_BLENDER="$BUILD/tests/avgen_fake_blender_mcp"
FAKE_HYTHON="$BUILD/tests/fake-houdini/bin/hython" # the stand-in for Houdini's hython (ADR-3092)

# Which tests run where: the Home process gets the tests tagged "home", the one started by a package the
# tests tagged "handed", the project process the rest.
"$APP" --e2e-list > "$OUT/tests.txt" 2>/dev/null
selects() { # group -> does the filter select any test in it?
  [ "$("$APP" --e2e-count "$FILTER" "$1" 2>/dev/null)" != 0 ]
}

run_group() { # group, extra avgen args...
  local group="$1"; shift
  local D="$OUT/$group"
  rm -rf "$D"; mkdir -p "$D/home/Desktop" "$D/home/Downloads" "$D/home/Documents" "$D/prefs" "$D/tmp"
  # The file the fixture keeps outside its project lives on the scratch Desktop, a folder Studio may read.
  [ "$group" = project ] && [ -d "$OUT/outside" ] && cp "$OUT/outside/"* "$D/home/Desktop/"
  # A stand-in Substance 3D Designer in the scratch home's Applications (the designer test points Settings at it).
  if [ -x "$BUILD/tests/avgen_fake_substance" ]; then
    mkdir -p "$D/home/Applications/Fake Designer.app/Contents/MacOS"
    for t in sbsrender sbscooker substance3d_baker; do
      cp "$BUILD/tests/avgen_fake_substance" "$D/home/Applications/Fake Designer.app/Contents/MacOS/$t"
    done
  fi
  # A stand-in Substance 3D Painter (it serves Painter's remote scripting on 127.0.0.1:60041; the painter test points
  # Settings at it), with one bundled smart material.
  if [ -x "$BUILD/tests/avgen_fake_painter" ]; then
    local P="$D/home/Applications/Fake Painter.app/Contents"
    mkdir -p "$P/MacOS" "$P/Resources/starter_assets/smart-materials/Metal"
    cp "$BUILD/tests/avgen_fake_painter" "$P/MacOS/Adobe Substance 3D Painter"
    printf 'spsm' > "$P/Resources/starter_assets/smart-materials/Metal/Iron Rusty.spsm"
  fi
  # The package's Studio is given the theme the Mac is not on, to see that the saved one is drawn (startup.saved-theme).
  local general=""
  if [ "$group" = handed ]; then
    general='"general":{"appearance":"Dark"},'
    defaults read -g AppleInterfaceStyle 2>/dev/null | grep -q Dark && general='"general":{"appearance":"Light"},'
  fi
  # The art lane's Blender and Houdini are the fakes; Claude is the fake (no account is ever read).
  printf '{"format":"avgen-settings","version":1,%s"claude":{"agents":{"blender":"%s","blenderMcp":"%s","houdini":"%s"}}}\n' \
    "$general" "$FAKE_BLENDER" "$FAKE_BLENDER" "$FAKE_HYTHON" > "$D/prefs/settings.json"
  local t0=$SECONDS
  env HOME="$D/home" AVGEN_PREFS_DIR="$D/prefs" TMPDIR="$E2E_TMP/" AVGEN_FAKE_CLAUDE="$FAKE_CLAUDE" AVGEN_FAKE_CLAUDE_LOG="$D/fake-claude.jsonl" \
      AVGEN_E2E_GROUP="$group" AVGEN_E2E_VISUAL="$VISUAL" AVGEN_E2E_ACCEPT="$ACCEPT" AVGEN_E2E_REPO="$ROOT" \
      "$APP" --size "$SIZE" --e2e "$FILTER" --e2e-out "$D" "$@" > "$D/studio.log" 2>&1
  local rc=$?
  echo "studio-e2e: $group: exit $rc ($((SECONDS - t0)) s); log $D/studio.log" | tee -a "$OUT/exits.txt"
  grep -E "studio-e2e: (PASS|FAIL|EXPECTED FAIL|UNEXPECTED PASS|SKIP|NOT RUN) " "$D/studio.log" | sed 's/^.*studio-e2e: /  /'
  if ! grep -q "studio-e2e: .* test(s):" "$D/studio.log"; then
    # No summary: Studio crashed or was stopped. Say so in the report rather than merging nothing.
    printf '{"run":"%s (%s)","results":[{"id":"%s.process","category":"harness","title":"the %s Studio process ran to the end","verdict":"FAIL","detail":"exit %s with no summary: see %s/studio.log"}]}\n' \
      "$FILTER" "$group" "$group" "$group" "$rc" "$group" > "$D/report.json"
  fi
  return $rc
}

: > "$OUT/exits.txt"
FAILED=0
if selects home; then
  run_group home --ai-script "$ROOT/tests/data/studio/e2e.ai-script.json" || FAILED=1
fi
if selects handed; then
  mkdir -p "$OUT/Handed.avgen"
  cp "$ROOT/tests/fixtures/response-board/audio-response-lab.json" "$ROOT/tests/fixtures/response-board/audio-response-lab.scene.json" "$OUT/Handed.avgen/"
  AVGEN_E2E_OPEN="$OUT/Handed.avgen" run_group handed || FAILED=1
fi
if selects project; then
  # A disposable copy of the fixture: the Audio Response Lab example (procedural, no third-party asset) plus one CC0
  # model and one generated sound in its own assets/, so "This project" has something of its own.
  P="$OUT/fixture"
  mkdir -p "$P/assets/models" "$P/assets/audio"
  if [ -n "${AVGEN_E2E_PROJECT:-}" ]; then
    SRC="$AVGEN_E2E_PROJECT"
    [ -d "$SRC" ] || SRC="$(dirname "$SRC")"
    [ -d "$SRC" ] || { echo "studio-e2e: AVGEN_E2E_PROJECT $AVGEN_E2E_PROJECT not found" >&2; exit 2; }
    cp -R "$SRC/." "$P/"
    if [ -f "$AVGEN_E2E_PROJECT" ]; then PROJ_JSON="$P/$(basename "$AVGEN_E2E_PROJECT")"
    else PROJ_JSON="$(ls "$P"/*.json | grep -v '\.scene\.json$' | grep -v '\.views\.json$' | head -1)"; fi
  else
    cp "$ROOT/tests/fixtures/response-board/audio-response-lab.json" "$ROOT/tests/fixtures/response-board/audio-response-lab.scene.json" "$P/"
    PROJ_JSON="$P/audio-response-lab.json"
  fi
  # One stem kept OUTSIDE the project (a generated tone, never a real asset): Overview lists it with Import.
  mkdir -p "$OUT/outside"
  python3 - "$OUT/outside/E2E-outside.wav" "$OUT/project/home/Desktop/E2E-outside.wav" "$PROJ_JSON" <<'PY'
import json, math, struct, sys, wave
wav, named, project = sys.argv[1], sys.argv[2], sys.argv[3]
with wave.open(wav, "wb") as w:
    w.setnchannels(1); w.setsampwidth(2); w.setframerate(8000)
    w.writeframes(b"".join(struct.pack("<h", int(8000 * math.sin(2 * math.pi * 110 * i / 8000))) for i in range(8000)))
doc = json.load(open(project))
doc.setdefault("assets", {}).setdefault("stems", []).append({"key": "e2e_outside", "label": "E2E outside", "file": {"path": named}})
json.dump(doc, open(project, "w"), indent=2)
PY
  [ -f "$ROOT/assets/kenney/grass.glb" ] && cp "$ROOT/assets/kenney/grass.glb" "$P/assets/models/e2e-grass.glb"
  run_group project --project "$PROJ_JSON" --workspace overview \
    --ai-script "$ROOT/tests/data/studio/e2e.ai-script.json" || FAILED=1
fi
"$APP" --e2e-merge "$OUT"
MERGED=$?
echo "studio-e2e: report $OUT/report.md"
[ $FAILED = 0 ] && [ $MERGED = 0 ] && exit 0
exit 1
