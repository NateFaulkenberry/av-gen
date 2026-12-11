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
# ONLY GENERATED TEXT IS EVER COPIED. A snapshot copies JSON (and .txt/.csv/.md) and nothing else: an output that holds
# a mesh, texture, image or audio file (.glb, .gltf, .bin, .png, .jpg, .exr, .hdr, .wav, .mp3, ...) or anything under a
# third-party or commercial folder (assets/aliens, musicians, _thirdparty, treeisle, imported) is NOT linked -- such a
# file may only ever be read in place, and a link to it would let a generator write through into the owner's file.
# Today that refuses Rainbow World's scene (123 GLBs); generate it in the worktree instead. `--self-check` lists what
# each output holds, by type and size, and what would be refused, without copying or linking anything.
#
# Usage: tools/link-generated-scenes.sh [--unlink] <worktree-path>
#        tools/link-generated-scenes.sh --self-check
#        tools/link-generated-scenes.sh --prune [N]       # keep the newest N snapshots per output (default 2)
#
# Tests that need one of these say so with the `[generated]` (or `[neon]`) tag and skip with the reason and the recipe
# when it is absent (tests/support/generated_input.hpp). A run in which every such test skipped did not run them.
set -euo pipefail

# The primary checkout is git's first worktree, not this script's folder: the script is run from a worktree as often
# as from the primary (it was first run that way, and called the worktree primary).
# awk must read ALL of git's output: an early `exit` closes the pipe, git gets SIGPIPE on a long worktree list, and
# pipefail then ends the whole script silently with status 141 (it did, mid-run, leaving scenes unlinked).
primary="$(git -C "$(dirname "${BASH_SOURCE[0]}")" worktree list --porcelain | awk '/^worktree / && !done {print $2; done = 1}')"
[[ -n "$primary" && -d "$primary" ]] || { echo "link-generated-scenes: cannot find the primary checkout (git worktree list gave '$primary')" >&2; exit 1; }
cache="${AVGEN_GENERATED_CACHE:-$HOME/Library/Caches/avgen/generated-scenes}"
ALLOWED_EXT="json txt csv md"
PROTECTED="assets/aliens musicians _thirdparty treeisle imported"

# Why <primary>/<rel> may not be copied, or nothing when it may: every file must be generated text.
refusal() {
    local rel="$1" f ext bad=""
    for p in $PROTECTED; do
        [[ "$rel" == *"$p"* ]] && { echo "it is under '$p' (third-party or commercial content)"; return; }
    done
    while IFS= read -r f; do
        ext="${f##*.}"; ext="$(echo "$ext" | tr 'A-Z' 'a-z')"
        [[ " $ALLOWED_EXT " == *" $ext "* ]] || bad="$bad $ext"
        for p in $PROTECTED; do [[ "$f" == *"/$p/"* ]] && bad="$bad $p/"; done
    done < <(cd "$primary" && find "$rel" -type f)
    if [[ -n "$bad" ]]; then
        echo "it holds files that are not generated text:$(echo $bad | tr ' ' '\n' | sort | uniq -c | tr '\n' ' ')"
    fi
    return 0
}

contents() {
    (cd "$primary" && find "$1" -type f -exec stat -f '%z %N' {} + ) | awk '{n=split($2,a,"."); ext=a[n]; c[ext]++; s[ext]+=$1}
        END {for (e in c) printf "%d .%s (%.1f MB) ", c[e], e, s[e]/1e6}'
}

mode=link
case "${1:-}" in
    --unlink) mode=unlink; shift ;;
    --self-check) mode=check; shift ;;
    --prune) mode=prune; shift ;;
esac

# path (relative to the repository) | the recipe that makes it [| copy]
# "copy": a writable real copy in the worktree instead of a read-only snapshot link. test_rift rewrites
# rift.scene.json in place, and a read-only file fails ten [rift] cases (coordinator, 2026-12-01: the read-only rule
# is Neon Dreams' scene only). A copy is the worktree's own file, so nothing can write through it.
entries=(
    "examples/neon-dreams/scene|python3 examples/neon-dreams/build.py (needs meshes/_thirdparty and the linked assets)"
    "examples/rainbow-world/scene|python3 examples/rainbow-world/build.py (Blender 5, about 20 minutes)"
    "examples/musical-geography/scene|python3 examples/musical-geography/build.py (Blender)"
    "examples/bioluminescent/rift.scene.json|python3 examples/bioluminescent/build.py|copy"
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
                [ -e "$root.partial/$prefix$b" ] || [ -L "$root.partial/$prefix$b" ] || ln -s "$sib" "$root.partial/$prefix$b"
            done
            prefix="$prefix$part/"
            mkdir -p "$root.partial/$prefix"
        done
        # the last component's siblings too (rift.scene.json's folder holds its build.py and meshes)
        for sib in "$primary/$prefix"*; do
            b="$(basename "$sib")"
            [[ "$b" == "${parts[${#parts[@]}-1]}" ]] && continue
            [ -e "$root.partial/$prefix$b" ] || [ -L "$root.partial/$prefix$b" ] || ln -s "$sib" "$root.partial/$prefix$b"
        done
        cp -Rp "$src" "$root.partial/$rel"
        echo "$rel" > "$root.partial/.avgen-generated-output"   # what this snapshot is of (--prune reads it)
        chmod -R a-w "$root.partial/$rel"
        mv "$root.partial" "$root"
    fi
    echo "$root/$rel"
}

if [[ "$mode" == check ]]; then
    for e in "${entries[@]}"; do
        rel="${e%%|*}"
        if [[ ! -e "$primary/$rel" ]]; then echo "$rel: absent in the primary checkout"; continue; fi
        why="$(refusal "$rel")"
        echo "$rel: $(contents "$rel")-- $([[ -n "$why" ]] && echo "REFUSED: $why" || echo "would be copied (generated text only)")"
    done
    exit 0
fi
if [[ "$mode" == prune ]]; then
    keep="${1:-2}"
    for e in "${entries[@]}"; do
        rel="${e%%|*}"
        # snapshots OF this output, newest first, by the marker each snapshot carries. Not by the path existing: every
        # snapshot's shadow links its siblings back to the primary, so every output's path "exists" in every snapshot
        # (the first --prune deleted Musical Geography's snapshot as Neon Dreams' that way).
        grep -lxF "$rel" "$cache"/*/.avgen-generated-output 2>/dev/null | xargs -I{} dirname {} | \
            xargs ls -dt 2>/dev/null | tail -n +"$((keep + 1))" | while read -r root; do
            chmod -R u+w "$root" 2>/dev/null || true
            rm -rf "$root"
            echo "pruned $root ($rel)"
        done
    done
    exit 0
fi
wt="${1:?usage: tools/link-generated-scenes.sh [--unlink] <worktree-path> | --self-check | --prune [N]}"
wt="$(cd "$wt" && pwd)"
[[ "$wt" == "$primary" ]] && { echo "link-generated-scenes: $wt is the primary checkout; nothing to link" >&2; exit 1; }
unlink=false; [[ "$mode" == unlink ]] && unlink=true

exclude="$(git -C "$wt" rev-parse --git-path info/exclude)"
[[ "$exclude" = /* ]] || exclude="$wt/$exclude"
linked=0; kept=0; missing=0; refused=0
for e in "${entries[@]}"; do
    rel="${e%%|*}"; recipe="${e#*|}"; how="link"
    if [[ "$recipe" == *"|copy" ]]; then recipe="${recipe%|copy}"; how="copy"; fi
    dest="$wt/$rel"; src="$primary/$rel"
    if $unlink; then
        if [[ -L "$dest" ]]; then rm "$dest"; echo "unlinked $rel"; fi
        continue
    fi
    if [[ "$how" == copy ]]; then
        if [[ -L "$dest" ]]; then
            echo "link-generated-scenes: $rel is a link; replacing it with a writable copy (tests rewrite it)" >&2
            rm "$dest"
        fi
        if [[ -e "$dest" ]]; then
            kept=$((kept + 1)); continue       # the worktree's own copy (or its own build's output): left alone
        fi
        if [[ ! -e "$src" ]]; then
            echo "absent in the primary checkout too: $rel -- $recipe"
            missing=$((missing + 1)); continue
        fi
        why="$(refusal "$rel")"
        if [[ -n "$why" ]]; then
            echo "NOT copied: $rel -- $why. Generate it in this worktree: $recipe"
            refused=$((refused + 1)); continue
        fi
        mkdir -p "$(dirname "$dest")"
        cp -p "$src" "$dest" && chmod u+w "$dest"
        grep -qxF "$rel" "$exclude" 2>/dev/null || echo "$rel" >> "$exclude"
        echo "copied $rel (a writable real file)"
        linked=$((linked + 1)); continue
    fi
    if [[ -L "$dest" && ! -e "$dest" ]]; then
        echo "link-generated-scenes: $rel is a dangling link (its snapshot was pruned); relinking" >&2
        rm "$dest"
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
    why="$(refusal "$rel")"
    if [[ -n "$why" ]]; then
        echo "NOT linked: $rel -- $why. Generate it in this worktree: $recipe"
        refused=$((refused + 1)); continue
    fi
    snap="$(snapshot "$rel")"
    mkdir -p "$(dirname "$dest")"
    [ -e "$dest" ] || [ -L "$dest" ] || ln -s "$snap" "$dest"
    grep -qxF "$rel" "$exclude" 2>/dev/null || echo "$rel" >> "$exclude"   # a symlink to a directory is not "dir/"
    echo "linked $rel -> read-only snapshot $snap"
    linked=$((linked + 1))
done
$unlink || echo "link-generated-scenes: $linked linked, $kept already present, $refused refused (not generated text), $missing absent everywhere ($wt)"
