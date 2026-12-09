#!/usr/bin/env bash
# Give a git worktree the assets it cannot get from git.
#
# `assets/` is half tracked and half not: the manifests and attribution files are in the repository,
# and the things they point at -- 1782 of the 1842 files, every .glb, .wav, .hdr and texture -- are
# gitignored because they are large and unchanging. So `git worktree add` produces a checkout whose
# manifests all resolve to nothing, and the tests that load them fail in ways that look like code
# faults and are not: "audio file not found", an empty squad, a missing environment map.
#
# This symlinks every asset file the worktree is missing back to the primary checkout. Symlinks
# rather than copies because these are gigabytes and read-only in practice, and per-file rather than
# one link over `assets/` because the directory itself contains tracked files that must stay real.
#
# Usage: tools/link-worktree-assets.sh [worktree-path ...]   (default: every worktree but the main one)
set -euo pipefail

# The primary checkout is git's first worktree, not necessarily the one this copy of the script is in: an agent runs
# its own worktree's (current) copy, and a primary at an older commit must not decide what gets linked (2026-12-01).
here="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
primary="$(git -C "$here" worktree list --porcelain | awk '/^worktree / && !found {print $2; found = 1}')"
[[ -n "$primary" ]] || primary="$here"
src="$primary/assets"
[[ -d "$src" ]] || { echo "no assets/ at $src" >&2; exit 1; }

targets=("$@")
if [[ ${#targets[@]} -eq 0 ]]; then
    while read -r path; do
        [[ "$path" == "$primary" ]] && continue
        targets+=("$path")
    done < <(git -C "$primary" worktree list --porcelain | awk '/^worktree /{print $2}')
fi

# Inputs the BUILD generates are never linked (115, 2026-11-30). A manifest entry with "build": true is made by the
# build (tests/CMakeLists.txt's GenerateManifestInput targets; assets/audio/lab-groove-120.wav today), so each worktree
# builds its own; a link to the primary's copy is a write-through -- the build, or anything else that writes that path
# in a worktree, rewrites the OWNER'S file. Entries that only carry a "command" (tools/ci/generate-audio.sh's scores)
# are NOT build outputs and are linked like any other asset (2026-12-01: skipping every "command" entry left nine
# scores out of every new worktree). Listed from every assets/**/manifest.json; [hygiene] keeps the two lists equal.
generated=()
while IFS= read -r rel; do
    [[ -n "$rel" ]] && generated+=("$rel")
# Read from THIS checkout's manifests, not the primary's: the primary may be at an older commit without the marks
# (2026-12-01: read from the owner's checkout, the list was empty and the groove was linked again).
done < <(python3 - "$here/assets" <<'PY' 2>/dev/null || echo "audio/lab-groove-120.wav"
import json, os, sys
root = sys.argv[1]
for d, _, files in os.walk(root):
    if "manifest.json" not in files:
        continue
    try:
        doc = json.load(open(os.path.join(d, "manifest.json")))
    except (OSError, ValueError):
        continue
    for v in doc.values() if isinstance(doc, dict) else [doc]:
        for e in v if isinstance(v, list) else []:
            if isinstance(e, dict) and e.get("build") is True and e.get("file"):
                print(os.path.relpath(os.path.join(root, e["file"]), root))
PY
)
is_generated() {
    local g
    for g in ${generated[@]+"${generated[@]}"}; do [[ "$1" == "$g" ]] && return 0; done
    return 1
}

for wt in "${targets[@]}"; do
    if [[ ! -d "$wt/assets" ]]; then
        echo "skip $wt (no assets/ -- not a checkout of this repository?)" >&2
        continue
    fi
    linked=0
    # An older run's link to a generated input is removed (only a link, never a real file): the build makes its own.
    for rel in ${generated[@]+"${generated[@]}"}; do
        dest="$wt/assets/$rel"
        if [[ -L "$dest" ]]; then
            rm "$dest"
            echo "$wt: removed the link to generated assets/$rel (the worktree's build makes its own)"
        fi
    done
    while read -r rel; do
        is_generated "$rel" && continue
        dest="$wt/assets/$rel"
        # Only ever fills a gap. A file the worktree genuinely has of its own is left alone, so
        # running this twice is a no-op and it can never overwrite work.
        [[ -e "$dest" || -L "$dest" ]] && continue
        mkdir -p "$(dirname "$dest")"
        [ -e "$dest" ] || [ -L "$dest" ] || ln -s "$src/$rel" "$dest"
        linked=$((linked + 1))
    done < <(cd "$src" && find . -type f -not -type l | sed 's|^\./||')
    echo "$wt: linked $linked asset file(s)"
    # Gitignored inputs that live outside assets/ (115 Stage B). Each is one directory link, made only where the
    # worktree has nothing of its own, for the same reason as above:
    #   examples/neon-dreams/meshes/_thirdparty -- Neon Dreams' island rocks (blender/nd_isles.py, the owner's)
    for rel in examples/neon-dreams/meshes/_thirdparty; do
        dest="$wt/$rel"
        if [[ -e "$primary/$rel" && ! -e "$dest" && ! -L "$dest" && -d "$(dirname "$dest")" ]]; then
            [ -e "$dest" ] || [ -L "$dest" ] || ln -s "$primary/$rel" "$dest"
            echo "$wt: linked $rel"
        fi
    done
done
