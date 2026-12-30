#!/usr/bin/env bash
# Publishes a built app (tools/package_app.sh, tools/ci/sign-app.sh) as a GitHub release of its own, v0.3.142, and marks it Latest
# (ADR-3416). Everything that installs or updates AV Gen asks releases/latest/download/latest.json.
#
#   tools/ci/publish.sh [--dry-run] <package-dir>      <package-dir> holds latest.json, the archive and appcast.xml
#
# Needs GH_TOKEN and GITHUB_REPOSITORY. --dry-run does every check and reads the releases, and changes nothing.
# Says published=true in GITHUB_OUTPUT when a release went out.
#
# The release is a draft, which nobody else can see, until every file is on it and has been compared; then one request makes it
# public and Latest. A number that is not higher than every release so far is refused, so a withdrawn version is never offered
# again. The newest KEEP releases keep their files; older ones keep only their tag and text.
set -euo pipefail
dry=0
[[ "${1:-}" == --dry-run ]] && { dry=1; shift; }
dir="${1:?usage: publish.sh [--dry-run] <package-dir>}"
repo="${GITHUB_REPOSITORY:?set GITHUB_REPOSITORY=owner/name}"
KEEP=10
die() { echo "publish: $*" >&2; exit 1; }
change() { if [[ $dry == 1 ]]; then echo "dry run, not done: $*"; else "$@"; fi; }

manifest="$dir/latest.json"
[[ -s "$manifest" ]] || die "no $manifest"
field() { python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))[sys.argv[2]])' "$manifest" "$1"; }
file="$(field file)"; commit="$(field commit)"; sha="$(field sha256)"; size="$(field size)"; date="$(field date)"
[[ "$file" =~ ^AV-Gen-[0-9]{8}-[0-9a-f]{9}-arm64\.zip$ ]] || die "unexpected archive name '$file'"
[[ "$commit" =~ ^[0-9a-f]{40}$ ]] || die "unexpected commit '$commit'"
[[ -s "$dir/$file" ]] || die "no $dir/$file"
[[ "$(shasum -a 256 "$dir/$file" | awk '{print $1}')" == "$sha" ]] || die "$file does not match the manifest's sha256"
[[ "$(wc -c < "$dir/$file" | tr -d ' ')" == "$size" ]] || die "$file does not match the manifest's size"

# For real, only a signed, notarized build that carries its installer. (A dry run passes, and says what is missing.)
refuse() { [[ $dry == 1 ]] || die "$1"; echo "publish: note: $1; publishing for real would fail"; }
[[ "$(field version)" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || refuse "version $(field version) is not a published kind (cmake/GitRevision.cmake)"
[[ -n "$(field teamId)" ]] || refuse "$file is not signed with a Developer ID"
unzip -Z1 "$dir/$file" | grep -x 'AV Gen.app/Contents/Resources/install.sh' >/dev/null || refuse "$file has no install.sh"

# The double-click installer (tools/ci/sign-pkg.sh). Without its certificate there is none, and the app is published alone.
optional() { python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get(sys.argv[2], ""))' "$manifest" "$1"; }
build="$(optional build)"
pkg="$(optional pkgFile)"
PKG=AV-Gen-Installer.pkg
others="$(find "$dir" -name '*.pkg' ! -name "${pkg:-none}")"
[[ -z "$others" ]] || die "a package latest.json does not name: $others"
if [[ -n "$pkg" ]]; then
    [[ "$pkg" == "$PKG" ]] || die "unexpected package name '$pkg'"
    [[ -s "$dir/$pkg" ]] || die "no $dir/$pkg"
    [[ "$(shasum -a 256 "$dir/$pkg" | awk '{print $1}')" == "$(field pkgSha256)" ]] || die "$pkg does not match the manifest's pkgSha256"
    [[ "$(wc -c < "$dir/$pkg" | tr -d ' ')" == "$(field pkgSize)" ]] || die "$pkg does not match the manifest's pkgSize"
    # The file itself is asked, not only the manifest: an unsigned package is never published.
    team="$(field teamId)"
    if [[ -z "$team" || "$(field pkgTeamId)" != "$team" ]]; then refuse "$pkg is not signed with a Developer ID Installer certificate"
    else "$(cd "$(dirname "$0")" && pwd -P)/check-pkg.sh" "$dir/$pkg" "$team" || refuse "$pkg did not pass its check"; fi
else
    echo "::warning title=No double-click installer::this build has no $PKG (its certificate is not set up); the app is published without it"
fi

# The feed AV Gen itself reads (tools/ci/sign-feed.sh), signed with the key whose public half the repository, and so the app, has.
here="$(cd "$(dirname "$0")" && pwd -P)"
feed="$dir/appcast.xml"
if [[ ! -s "$feed" ]]; then refuse "there is no signed update feed (appcast.xml)"
else "$here/check-feed.sh" "$feed" "$manifest" "$dir/$file" "${AVGEN_UPDATE_PUBLIC_KEY:-$here/../../resources/update-public-key.txt}" \
    || refuse "the update feed did not pass its check"; fi

work="$(mktemp -d)"
trap 'rm -rf "${work:?}"' EXIT
version="$(field version)"
TAG="v${version%%+*}"

# Every release, drafts too: id, tag, draft, commit.
releases() { gh api --paginate "repos/$repo/releases?per_page=100" --jq '.[] | [.id, .tag_name, .draft, .target_commitish] | @tsv'; }
releases > "$work/releases.txt" || die "cannot read the releases"
# The highest version so far, Latest or not: "0.3.141 <commit>", or nothing.
highest="$(awk -F'\t' '$3 == "false" && $2 ~ /^v[0-9]+\.[0-9]+\.[0-9]+$/ { print substr($2, 2), $4 }' "$work/releases.txt" \
           | sort -t. -k1,1n -k2,2n -k3,3n | tail -1)"
was="${highest%% *}"
if [[ -n "$was" ]]; then
    current="${highest#* }"
    if [[ "$current" == "$commit" ]]; then echo "publish: $commit is already published as $was"; exit 0; fi
    if [[ "$(printf '%s\n%s\n' "$was" "${TAG#v}" | sort -t. -k1,1n -k2,2n -k3,3n | tail -1)" == "$was" ]]; then
        # "ahead": the published commit already contains ours, so ours is the older build.
        relation="$(gh api "repos/$repo/compare/$commit...$current" --jq .status 2>/dev/null || echo unknown)"
        [[ "$relation" == ahead ]] || die "$version is not higher than $was, which is published: Macs would not take it"
        echo "publish: $was is newer than $version; nothing to do"
        exit 0
    fi
fi
[[ "$build" == "${TAG#v}" ]] || die "the app's build number is '${build:-none}', not ${TAG#v}"

# What's New since the last published version, from the list the app carries.
unzip -p "$dir/$file" 'AV Gen.app/Contents/Resources/whats-new.json' > "$work/whats-new.json" 2>/dev/null \
    || refuse "$file has no whats-new.json"
python3 - "$work/whats-new.json" "$was" > "$work/new.txt" <<'PY'
import json, sys
try:
    entries = json.load(open(sys.argv[1]))["entries"]
except ValueError:
    entries = []
key = lambda v: [int(n) for n in v.split(".")]
since = key(sys.argv[2]) if sys.argv[2] else [0]
print("\n".join("- " + e["text"] for e in entries if key(e["version"]) > since) or "- Small fixes.")
PY

how="use the AV Gen installer script (docs/install.md), or download $file, double-click it and move AV Gen.app to Applications."
sums="SHA-256 of $file: $sha"
if [[ -n "$pkg" ]]; then
    how="download $pkg, double-click it and follow it. Or use the installer script (docs/install.md)."
    sums="$sums
SHA-256 of $pkg: $(field pkgSha256)"
fi
{
    cat "$work/new.txt"
    cat <<NOTES

**This is an early version, for testing.** It is made from the newest commit on main whose build and CPU tests passed. GPU
tests are not run on GitHub's machines.

Needs macOS 26 or newer on an Apple silicon Mac. The app is signed with a Developer ID and notarized by Apple.

Install: $how

Song analysis uses the Beat This! model for beats and bar lines (CPJKU, MIT licence, included) and, on macOS 27 or newer,
Apple's music analysis for sections and key. On macOS 26 AV Gen's own analysis gives the sections and key.

Compared with a build from source it has no path-tracer denoiser (Open Image Denoise), no example projects and no
developer tools. NDI output does not work in it.

Built from commit $commit ($date).
$sums
NOTES
} > "$work/notes.md"

drop_drafts() { # what a run that was stopped left behind; a draft never has a tag
    local id tag draft _
    while IFS=$'\t' read -r id tag draft _; do
        [[ "$tag" == "$TAG" && "$draft" == true ]] || continue
        change gh api -X DELETE "repos/$repo/releases/$id" --silent
    done < "$work/releases.txt"
}
# GitHub does not let the Actions token tag a commit whose .github/workflows/ differ from main's newest (a later push changed
# one while this run was going). That push publishes this work too. Anything else is a failure.
refused_tag() {
    local differ
    releases > "$work/releases.txt" && drop_drafts
    differ="$(gh api "repos/$repo/compare/$commit...main" --jq '[.files[].filename | select(startswith(".github/workflows/"))] | length' 2>/dev/null || echo 0)"
    [[ "$differ" =~ ^[1-9][0-9]*$ ]] || die "GitHub refused the release (above); nothing was published"
    echo "::warning title=Not published::a later push changed a workflow, so GitHub refuses the tag $TAG at ${commit:0:9}. The run of that push publishes this work."
    exit 0
}

drop_drafts
files=("$dir/$file" "$manifest" "$feed")
[[ -z "$pkg" ]] || files+=("$dir/$pkg")
change gh release create "$TAG" --repo "$repo" --draft --target "$commit" --title "AV Gen ${TAG#v} (early version)" \
    --notes-file "$work/notes.md" "${files[@]}" || refused_tag
if [[ $dry == 0 ]]; then
    # What GitHub holds is what was checked above, every byte.
    gh release view "$TAG" --repo "$repo" --json assets --jq '.assets[] | [.name, .digest] | @tsv' | LC_ALL=C sort > "$work/there.txt" || die "cannot read the draft back"
    for f in "${files[@]}"; do
        printf '%s\tsha256:%s\n' "$(basename "$f")" "$(shasum -a 256 "$f" | awk '{print $1}')"
    done | LC_ALL=C sort > "$work/here.txt"
    if ! diff "$work/here.txt" "$work/there.txt"; then
        releases > "$work/releases.txt" && drop_drafts
        die "GitHub does not hold the files that were sent; nothing was published"
    fi
fi
change gh release edit "$TAG" --repo "$repo" --draft=false --prerelease=false --latest || refused_tag
[[ $dry == 1 || -z "${GITHUB_OUTPUT:-}" ]] || echo "published=true" >> "$GITHUB_OUTPUT"

# Older releases lose their files. Not worth failing a finished publish over.
if [[ $dry == 0 ]] && releases > "$work/releases.txt"; then
    awk -F'\t' '$3 == "false" && $2 ~ /^v[0-9]+\.[0-9]+\.[0-9]+$/ { print substr($2, 2) }' "$work/releases.txt" \
        | sort -t. -k1,1nr -k2,2nr -k3,3nr | tail -n +$((KEEP + 1)) > "$work/old.txt"
    while IFS= read -r old; do
        gh release view "v$old" --repo "$repo" --json assets --jq '.assets[].name' < /dev/null > "$work/names.txt" || continue
        while IFS= read -r name; do
            gh release delete-asset "v$old" "$name" --repo "$repo" --yes < /dev/null || echo "::warning::$name of $old stays"
        done < "$work/names.txt"
    done < "$work/old.txt"
fi
echo "publish: $([[ $dry == 1 ]] && echo 'dry run of' || echo 'published') $TAG, $file"
