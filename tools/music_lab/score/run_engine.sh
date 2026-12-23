#!/bin/bash
# Exports the engine's answers for songs and scores them, one process at a time, niced, resumable.
#
#   run_engine.sh --exe PATH_TO_avgen_music_export --py LAB_VENV_PYTHON --estimates DIR --reports DIR \
#                 --songs DIR... [--include GLOB]... [--exclude GLOB]... [--input mix] [--stems] [--version TEXT] [--name NAME]
#
# Songs are the folders under each --songs DIR (or a folder holding truth.json) whose id matches an --include glob
# (all, if none) and no --exclude glob. An estimate that already exists is kept, so a stopped run resumes where it
# stopped; delete the file to redo it. A song whose export fails is listed in <reports>/<name>.failed and the run goes
# on. Holdout songs are never exported. The scorer is run last, on exactly those songs.
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
EXE="" PY="" EST="" REP="" INPUT="mix" VERSION="unversioned" NAME="engine"
SONGS=() INC=() EXC=() STEMS=()
while [ $# -gt 0 ]; do
  case "$1" in
    --exe) EXE="$2"; shift 2;;
    --py) PY="$2"; shift 2;;
    --estimates) EST="$2"; shift 2;;
    --reports) REP="$2"; shift 2;;
    --songs) shift; while [ $# -gt 0 ] && [[ "$1" != --* ]]; do SONGS+=("$1"); shift; done;;
    --include) INC+=("$2"); shift 2;;
    --exclude) EXC+=("$2"); shift 2;;
    --input) INPUT="$2"; shift 2;;
    --stems) STEMS=(--stems); shift;;
    --version) VERSION="$2"; shift 2;;
    --name) NAME="$2"; shift 2;;
    *) echo "unknown argument: $1" >&2; exit 2;;
  esac
done
if [ -z "$EXE" ] || [ -z "$PY" ] || [ -z "$EST" ] || [ -z "$REP" ] || [ ${#SONGS[@]} -eq 0 ]; then
  echo "usage: run_engine.sh --exe EXE --py PYTHON --estimates DIR --reports DIR --songs DIR... [--include GLOB]..." >&2
  exit 2
fi
mkdir -p "$EST/engine" "$REP"
FAILED="$REP/$NAME.failed"; : > "$FAILED"

matches() { # id glob...
  local id="$1"; shift
  local g
  for g in "$@"; do case "$id" in $g) return 0;; esac; done
  return 1
}

done_n=0 skipped=0 failed=0
for root in "${SONGS[@]}"; do
  if [ -f "$root/truth.json" ]; then dirs=("$root"); else dirs=("$root"/*/); fi
  for d in "${dirs[@]}"; do
    d="${d%/}"; [ -f "$d/truth.json" ] || continue
    id="$(basename "$d")"
    if [ ${#INC[@]} -gt 0 ] && ! matches "$id" "${INC[@]}"; then continue; fi
    if [ ${#EXC[@]} -gt 0 ] && matches "$id" "${EXC[@]}"; then continue; fi
    use="$("$PY" -I -c 'import json,sys; print(json.load(open(sys.argv[1])).get("use",""))' "$d/truth.json" 2>/dev/null)"
    if [ "$use" = "holdout" ]; then echo "skip $id (holdout)"; continue; fi
    out="$EST/engine/$id.json"
    if [ -s "$out" ]; then skipped=$((skipped+1)); continue; fi
    if nice -n 10 "$EXE" "$d" --out "$out.part" --input "$INPUT" --method-version "$VERSION" ${STEMS[@]+"${STEMS[@]}"}; then
      mv "$out.part" "$out"; done_n=$((done_n+1)); echo "ok   $id"
    else
      # keep the estimate the exporter wrote (it names the reason in `unavailable`); note the failure
      [ -s "$out.part" ] && mv "$out.part" "$out"
      echo "$id" >> "$FAILED"; failed=$((failed+1)); echo "FAIL $id"
    fi
  done
done
echo "exported $done_n, kept $skipped, failed $failed (see $FAILED)"

args=(--songs "${SONGS[@]}" --estimates "$EST" --method engine --out "$REP/$NAME.json" --md "$REP/$NAME.md")
for g in ${INC[@]+"${INC[@]}"}; do args+=(--include "$g"); done
for g in ${EXC[@]+"${EXC[@]}"}; do args+=(--exclude "$g"); done
nice -n 10 "$PY" -I "$HERE/score.py" "${args[@]}"
