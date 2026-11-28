#!/usr/bin/env bash
# Give a git worktree the GENERATED scenes it cannot get from git (ADR-2234).
#
# Several reference scenes are build outputs, gitignored: Neon Dreams (examples/neon-dreams/build.py, and its
# commercial cast under meshes/_thirdparty, which is never committed), Rainbow World and Musical Geography (Blender,
# about 20 minutes each), the Rift and Aurora Borealis. A fresh worktree has none of them, so every test and benchmark
# that names one either skips or, worse, fails in a way that looks like a code defect. This links each one that the
# primary checkout has, as a symlink, the way tools/link-worktree-assets.sh links assets.
#
# THE LINKS ARE READ-ONLY BY CONVENTION, NOT BY PERMISSION: they point INTO the owner's checkout, so a generator run
# in the worktree (`build.py`) would write through them into it. Never regenerate a linked scene in a worktree; run
# `tools/link-generated-scenes.sh --unlink <worktree>` first, then generate. A path the worktree already has (a real
# file or directory, e.g. a scene this branch generated itself) is left alone.
#
# Usage: tools/link-generated-scenes.sh [--unlink] <worktree-path>
#
# Tests that need one of these say so with the `[generated]` (or `[neon]`) tag and skip with the reason and the recipe
# when it is absent (tests/support/generated_input.hpp). A run in which every such test skipped did not run them.
set -euo pipefail

# The primary checkout is git's first worktree, not this script's folder: the script is run from a worktree as often
# as from the primary (it was first run that way, and called the worktree primary).
primary="$(git -C "$(dirname "${BASH_SOURCE[0]}")" worktree list --porcelain | awk '/^worktree /{print $2; exit}')"
unlink=false
if [[ "${1:-}" == "--unlink" ]]; then unlink=true; shift; fi
wt="${1:?usage: tools/link-generated-scenes.sh [--unlink] <worktree-path>}"
wt="$(cd "$wt" && pwd)"
[[ "$wt" == "$primary" ]] && { echo "link-generated-scenes: $wt is the primary checkout; nothing to link" >&2; exit 1; }

# path (relative to the repository) | the recipe that makes it
entries=(
    "examples/neon-dreams/meshes/_thirdparty|the owner's commercial cast (never committed; copy from the owner's checkout)"
    "examples/neon-dreams/scene|python3 examples/neon-dreams/build.py (needs meshes/_thirdparty and the linked assets)"
    "examples/rainbow-world/scene|python3 examples/rainbow-world/build.py (Blender 5, about 20 minutes)"
    "examples/musical-geography/scene|python3 examples/musical-geography/build.py (Blender)"
    "examples/bioluminescent/rift.scene.json|python3 examples/bioluminescent/build.py"
    "examples/aurora-borealis/scene|python3 examples/aurora-borealis/build.py"
)

exclude="$(git -C "$wt" rev-parse --git-path info/exclude)"
[[ "$exclude" = /* ]] || exclude="$wt/$exclude"
linked=0; kept=0; missing=0
for e in "${entries[@]}"; do
    rel="${e%%|*}"; recipe="${e#*|}"
    dest="$wt/$rel"; src="$primary/$rel"
    if $unlink; then
        if [[ -L "$dest" ]]; then rm "$dest"; echo "unlinked $rel"; fi
        continue
    fi
    if [[ -e "$dest" || -L "$dest" ]]; then
        kept=$((kept + 1)); continue           # the worktree's own (or already linked): left alone
    fi
    if [[ ! -e "$src" ]]; then
        echo "absent in the primary checkout too: $rel -- $recipe"
        missing=$((missing + 1)); continue
    fi
    mkdir -p "$(dirname "$dest")"
    ln -s "$src" "$dest"
    grep -qxF "$rel" "$exclude" 2>/dev/null || echo "$rel" >> "$exclude"   # a symlink to a directory is not "dir/"
    echo "linked $rel"
    linked=$((linked + 1))
done
$unlink || echo "link-generated-scenes: $linked linked, $kept already present, $missing absent everywhere ($wt)"
