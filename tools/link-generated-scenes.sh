#!/usr/bin/env bash
# Give a git worktree the GENERATED scenes it cannot get from git (ADR-2234).
#
# Several reference scenes are build outputs, gitignored: Neon Dreams' scene (examples/neon-dreams/build.py), Rainbow
# World and Musical Geography (Blender, about 20 minutes each), the Rift and Aurora Borealis. A fresh worktree has none
# of them, so every test and benchmark that names one either skips or fails in a way that looks like a code defect.
# Generated OUTPUTS only: input assets (Neon Dreams' meshes/_thirdparty, assets/*) are tools/link-worktree-assets.sh's.
#
# SAFE BY DESIGN: the worktree never links into the owner's checkout. Each output is copied once into a READ-ONLY
# snapshot under ~/Library/Caches/avgen/generated-scenes/<content key>/, laid out as a shadow of the repository -- the
# output itself copied and `chmod a-w`, every sibling directory on its path a symlink back to the primary checkout, so
# the scene's relative references (../../assets, ../meshes) still resolve, because the engine canonicalises a scene's
# path through the link. The worktree links to the snapshot. A generator run in the worktree (`build.py`) that would
# write through the link fails with "Permission denied" instead of writing into the owner's checkout; to regenerate in
# a worktree, `--unlink` first. A new primary output (different sizes or mtimes) gets a new snapshot.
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
cache="${AVGEN_GENERATED_CACHE:-$HOME/Library/Caches/avgen/generated-scenes}"

# path (relative to the repository) | the recipe that makes it
entries=(
    "examples/neon-dreams/scene|python3 examples/neon-dreams/build.py (needs meshes/_thirdparty and the linked assets)"
    "examples/rainbow-world/scene|python3 examples/rainbow-world/build.py (Blender 5, about 20 minutes)"
    "examples/musical-geography/scene|python3 examples/musical-geography/build.py (Blender)"
    "examples/bioluminescent/rift.scene.json|python3 examples/bioluminescent/build.py"
    "examples/aurora-borealis/scene|python3 examples/aurora-borealis/build.py"
)

# A read-only snapshot of <primary>/<rel>, in a shadow of the repository so relative references resolve.
snapshot() {
    local rel="$1" src="$primary/$1" key root prefix part
    key=$( (cd "$primary" && find "$rel" -type f -exec stat -f '%N %z %m' {} + | sort) | shasum | cut -c1-16)
    root="$cache/$key"
    if [[ ! -e "$root/$rel" ]]; then
        rm -rf "$root.partial"
        mkdir -p "$root.partial"
        prefix=""
        IFS='/' read -r -a parts <<< "$rel"
        for ((i = 0; i < ${#parts[@]} - 1; i++)); do
            part="${parts[$i]}"
            for sib in "$primary/$prefix"*; do
                b="$(basename "$sib")"
                [[ "$b" == "$part" ]] && continue
                ln -s "$sib" "$root.partial/$prefix$b"
            done
            prefix="$prefix$part/"
            mkdir -p "$root.partial/$prefix"
        done
        # the last component's siblings too (rift.scene.json's folder holds its build.py and meshes)
        for sib in "$primary/$prefix"*; do
            b="$(basename "$sib")"
            [[ "$b" == "${parts[${#parts[@]}-1]}" ]] && continue
            ln -s "$sib" "$root.partial/$prefix$b"
        done
        cp -Rp "$src" "$root.partial/$rel"
        chmod -R a-w "$root.partial/$rel"
        mv "$root.partial" "$root"
    fi
    echo "$root/$rel"
}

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
    if [[ -L "$dest" ]]; then
        target="$(readlink "$dest")"
        if [[ "$target" == "$primary/"* ]]; then
            # An older link straight into the owner's checkout (before snapshots): a generator could write through it.
            echo "link-generated-scenes: $rel links INTO THE OWNER'S CHECKOUT; replacing it with a read-only snapshot" >&2
            rm "$dest"
        else
            kept=$((kept + 1)); continue
        fi
    elif [[ -e "$dest" ]]; then
        kept=$((kept + 1)); continue           # the worktree's own (it generated it): left alone
    fi
    if [[ ! -e "$src" ]]; then
        echo "absent in the primary checkout too: $rel -- $recipe"
        missing=$((missing + 1)); continue
    fi
    snap="$(snapshot "$rel")"
    mkdir -p "$(dirname "$dest")"
    ln -s "$snap" "$dest"
    grep -qxF "$rel" "$exclude" 2>/dev/null || echo "$rel" >> "$exclude"   # a symlink to a directory is not "dir/"
    echo "linked $rel -> read-only snapshot $snap"
    linked=$((linked + 1))
done
$unlink || echo "link-generated-scenes: $linked linked, $kept already present, $missing absent everywhere ($wt)"
