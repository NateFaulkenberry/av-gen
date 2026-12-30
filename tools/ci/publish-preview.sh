#!/usr/bin/env bash
# Puts a built app (tools/package_app.sh, tools/ci/sign-app.sh) on the rolling pre-release `preview`, which the installer reads at
# releases/download/preview/preview.json.
#
#   tools/ci/publish-preview.sh [--dry-run] <package-dir>      <package-dir> holds preview.json and the archive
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
die() { echo "publish-preview: $*" >&2; exit 1; }
change() { if [[ $dry == 1 ]]; then echo "dry run, not done: $*"; else "$@"; fi; }

manifest="$dir/preview.json"
[[ -s "$manifest" ]] || die "no $manifest"
field() { python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))[sys.argv[2]])' "$manifest" "$1"; }
file="$(field file)"; commit="$(field commit)"; sha="$(field sha256)"; size="$(field size)"; date="$(field date)"
[[ "$file" =~ ^AV-Gen-[0-9]{8}-[0-9a-f]{9}-arm64\.zip$ ]] || die "unexpected archive name '$file'"
[[ "$commit" =~ ^[0-9a-f]{40}$ ]] || die "unexpected commit '$commit'"
[[ -s "$dir/$file" ]] || die "no $dir/$file"
[[ "$(shasum -a 256 "$dir/$file" | awk '{print $1}')" == "$sha" ]] || die "$file does not match the manifest's sha256"
[[ "$(wc -c < "$dir/$file" | tr -d ' ')" == "$size" ]] || die "$file does not match the manifest's size"

# For real, only a signed, notarized build that carries its installer. (A dry run passes, and says what is missing.)
refuse() { [[ $dry == 1 ]] || die "$1"; echo "publish-preview: note: $1; publishing for real would fail"; }
[[ "$(field version)" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || refuse "version $(field version) is not a published kind (cmake/GitRevision.cmake)"
[[ -n "$(field teamId)" ]] || refuse "$file is not signed with a Developer ID"
unzip -Z1 "$dir/$file" | grep -x 'AV Gen.app/Contents/Resources/install.sh' >/dev/null || refuse "$file has no install.sh"

# The double-click installer (tools/ci/sign-pkg.sh). Without its certificate there is none, and the app is published alone.
optional() { python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get(sys.argv[2], ""))' "$manifest" "$1"; }
build="$(optional build)"
pkg="$(optional pkgFile)"
PKG=AV-Gen-Installer.pkg
others="$(find "$dir" -name '*.pkg' ! -name "${pkg:-none}")"
[[ -z "$others" ]] || die "a package preview.json does not name: $others"
if [[ -n "$pkg" ]]; then
    [[ "$pkg" == "$PKG" ]] || die "unexpected package name '$pkg'"
    [[ -s "$dir/$pkg" ]] || die "no $dir/$pkg"
    [[ "$(shasum -a 256 "$dir/$pkg" | awk '{print $1}')" == "$(field pkgSha256)" ]] || die "$pkg does not match the manifest's pkgSha256"
    [[ "$(wc -c < "$dir/$pkg" | tr -d ' ')" == "$(field pkgSize)" ]] || die "$pkg does not match the manifest's pkgSize"
    # The file itself is asked, not only the manifest: an unsigned package is never published.
    team="$(field teamId)"
    if [[ -z "$team" || "$(field pkgTeamId)" != "$team" ]]; then refuse "$pkg is not signed with a Developer ID Installer certificate"
    else "$(cd "$(dirname "$0")" && pwd -P)/check-pkg.sh" "$dir/$pkg" "$team" || refuse "$pkg did not pass its check"; fi
else # an earlier signed package stays: it installs, and avgen update brings its app up to date
    echo "::warning title=No double-click installer::this build has no $PKG (its certificate is not set up); the app is published without it"
fi

work="$(mktemp -d)"
trap 'rm -rf "${work:?}"' EXIT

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
        die "this build's number (${build:-none}) is not higher than the published one's ($was): Macs would take it for an older build"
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

Song analysis uses the Beat This! model for beats and bar lines (CPJKU, MIT licence, included) and, on macOS 27 or newer,
Apple's music analysis for sections and key. On macOS 26 AV Gen's own analysis gives the sections and key.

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
change gh release upload "$TAG" "$manifest" --repo "$repo" --clobber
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
