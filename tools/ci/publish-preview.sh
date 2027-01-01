#!/usr/bin/env bash
# Puts a built app (tools/package_app.sh, tools/ci/sign-app.sh) on the rolling pre-release `preview` (ADR-3416).
#
#   tools/ci/publish-preview.sh [--dry-run] <package-dir>      <package-dir> holds latest.json and the archive
#
# AV Gen 0.3.77, the first version out, asks releases/download/preview/preview.json for the next one and knows no other address. So
# that address always has the newest version, also when each has a release of its own (publish.sh). preview.json is latest.json
# under its old name.
#
# Needs GH_TOKEN and GITHUB_REPOSITORY. --dry-run does every check and reads the release, and changes nothing.
#
# Order matters: the archive goes up first and preview.json last, so a reader never sees a manifest without its archive.
# A run for an older commit that finishes late changes nothing. The last KEEP archives stay, so a download that began
# before a publish still finishes.
set -euo pipefail
dry=0
[[ "${1:-}" == --dry-run ]] && { dry=1; shift; }
dir="${1:?usage: publish-preview.sh [--dry-run] <package-dir>}"
repo="${GITHUB_REPOSITORY:?set GITHUB_REPOSITORY=owner/name}"
TAG=preview
KEEP=3
me=publish-preview
source "$(dirname "$0")/package-checks.sh"

work="$(mktemp -d)"
trap 'rm -rf "${work:?}"' EXIT
mkdir "$work/out"
cp "$manifest" "$work/out/preview.json"

exists=0
if gh release view "$TAG" --repo "$repo" --json assets > "$work/release.json" 2> "$work/err"; then
    exists=1
elif ! grep -qi 'release not found' "$work/err"; then
    cat "$work/err" >&2
    die "cannot read the release"
fi

if [[ $exists == 1 ]] && python3 -c 'import json,sys; sys.exit(0 if any(a["name"]=="preview.json" for a in json.load(open(sys.argv[1]))["assets"]) else 1)' "$work/release.json"; then
    gh release download "$TAG" --repo "$repo" --pattern preview.json --dir "$work"
    current="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["commit"])' "$work/preview.json")"
    if [[ "$current" == "$commit" ]]; then
        echo "publish-preview: $commit is already published"
        exit 0
    fi
    # "ahead": the published commit already contains ours, so ours is the older build.
    relation="$(gh api "repos/$repo/compare/$commit...$current" --jq .status 2>/dev/null || echo unknown)"
    if [[ "$relation" == ahead ]]; then
        echo "publish-preview: the published build ($current) is newer than $commit; nothing to do"
        exit 0
    fi
    # The number that keeps an older build from replacing a newer app must rise with every build (tools/package_app.sh).
    was="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("build", ""))' "$work/preview.json")"
    if [[ -n "$was" && ( -z "$build" || "$(printf '%s\n%s\n' "$was" "$build" | sort -t. -k1,1n -k2,2n -k3,3n | tail -1)" == "$was" ) ]]; then
        refuse "this build's number (${build:-none}) is not higher than the published one's ($was): Macs would take it for an older build"
    fi
    echo "publish-preview: replacing $current ($relation)"
fi

how="use the AV Gen installer script (docs/install.md), or download $file, double-click it and move AV Gen.app to Applications."
sums="SHA-256 of $file: $sha"
if [[ -n "$pkg" ]]; then
    how="download $pkg, double-click it and follow it. Or use the installer script (docs/install.md)."
    sums="$sums
SHA-256 of $pkg (version $(field version), commit ${commit:0:9}): $(field pkgSha256)"
fi
cat > "$work/notes.md" <<NOTES
A ready-built AV Gen for testing. This is a pre-release: it is made from the newest commit on main whose build and CPU
tests passed, and it is replaced by the next one. GPU tests are not run on GitHub's machines.

Needs macOS 26 or newer on an Apple silicon Mac. The app is signed with a Developer ID and notarized by Apple.

Install: $how

Song analysis uses the Beat This! model for beats and bar lines (CPJKU, MIT license, included) and, on macOS 27 or newer,
Apple's music analysis for sections and key. On macOS 26 AV Gen's own analysis gives the sections and key.

You may use AV Gen for any creative work, paid or not. You may not give or sell copies of it to others: see LICENSE in the
source.

Compared with a build from source it has no path-tracer denoiser (Open Image Denoise), no example projects and no
developer tools. NDI output does not work in it.

Version $(field version), built from commit $commit ($date).
$sums
NOTES

# GitHub does not let the Actions token create or move a tag at a commit whose .github/workflows/ differ from main's
# newest (it happens when a later push changed a workflow before this run finished). The build is still good: the
# release is then made with its tag at main's newest commit, and the notes and preview.json name the commit built.
if [[ $exists == 0 ]]; then
    create=(gh release create "$TAG" --repo "$repo" --prerelease --latest=false --title "AV Gen preview build"
            --notes-file "$work/notes.md")
    if ! change "${create[@]}" --target "$commit"; then
        echo "::warning title=Preview tag::GitHub refused a tag at $commit; creating the release on main instead"
        change "${create[@]}"
    fi
fi
change gh release upload "$TAG" "$dir/$file" --repo "$repo" --clobber
[[ -z "$pkg" ]] || change gh release upload "$TAG" "$dir/$pkg" --repo "$repo" --clobber
change gh release upload "$TAG" "$work/out/preview.json" --repo "$repo" --clobber
if [[ $exists == 1 ]]; then
    change gh release edit "$TAG" --repo "$repo" --prerelease --latest=false --notes-file "$work/notes.md"
    # The tag follows the build, so the release page's source archive is the source of what it offers.
    change gh api -X PATCH "repos/$repo/git/refs/tags/$TAG" -f "sha=$commit" -F force=true --silent \
        || echo "::warning title=Preview tag::the build is published, but GitHub refused to move the tag $TAG to $commit"
fi

# Old archives: keep the newest $KEEP, and never remove the one the manifest names.
if [[ $exists == 1 ]]; then
    gh release view "$TAG" --repo "$repo" --json assets > "$work/release.json"
    python3 - "$work/release.json" "$file" "$KEEP" <<'PY' > "$work/old.txt"
import json, sys
assets = [a for a in json.load(open(sys.argv[1]))["assets"]
          if a["name"].startswith("AV-Gen-") and a["name"].endswith(".zip") and a["name"] != sys.argv[2]]
assets.sort(key=lambda a: a["createdAt"], reverse=True)
for a in assets[int(sys.argv[3]) - 1:]:
    print(a["name"])
PY
    while IFS= read -r old; do
        [[ -n "$old" ]] && change gh release delete-asset "$TAG" "$old" --repo "$repo" --yes
    done < "$work/old.txt"
fi
echo "publish-preview: $([[ $dry == 1 ]] && echo 'dry run of' || echo 'published') $file"
