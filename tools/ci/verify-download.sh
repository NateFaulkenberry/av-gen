#!/bin/bash
# Downloads the published build again, as a stranger would, and checks it.
#
# Asks GitHub's "Latest", as the installer and AV Gen do; with "preview", the rolling pre-release (tools/ci/publish-preview.sh).
#
#   tools/ci/verify-download.sh <commit> [preview]      needs GITHUB_REPOSITORY=owner/name
set -euo pipefail
commit="${1:?usage: verify-download.sh <commit> [preview]}"
which="${2:-latest}"
releases="https://github.com/${GITHUB_REPOSITORY:?}/releases"
die() { echo "verify-download: FAIL: $*" >&2; exit 1; }
work="$(mktemp -d)"
trap 'rm -rf "${work:?}"' EXIT
fetch() { curl -fsSL --retry 5 --retry-delay 5 --retry-all-errors -o "$2" "$1"; }

case "$which" in
latest) fetch "$releases/latest/download/latest.json" "$work/latest.json" ;;
preview) fetch "$releases/download/preview/preview.json" "$work/latest.json" ;;
*) die "no such release: $which" ;;
esac
field() { python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))[sys.argv[2]])' "$work/latest.json" "$1"; }
published="$(field commit)"
if [ "$published" != "$commit" ]; then
    [ "$which" = latest ] || { echo "verify-download: the preview holds $published (a newer build, which its own run checks); nothing to do"; exit 0; }
    die "Latest is $published, not $commit"
fi
version="$(field version)"
[[ "$version" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || die "unexpected version '$version'"
base="$releases/download/v$version" # what is checked is one release, whatever is published meanwhile
[ "$which" = latest ] || base="$releases/download/preview"
file="$(field file)"
[[ "$file" =~ ^AV-Gen-[0-9]{8}-[0-9a-f]{9}-arm64\.zip$ ]] || die "unexpected archive name '$file'"
fetch "$base/$file" "$work/$file"
[ "$(shasum -a 256 "$work/$file" | awk '{print $1}')" = "$(field sha256)" ] || die "sha256 differs from latest.json"
here="$(cd "$(dirname "$0")" && pwd -P)"
if [ "$which" = latest ]; then
    fetch "$releases/latest/download/appcast.xml" "$work/appcast.xml"
    "$here/check-feed.sh" "$work/appcast.xml" "$work/latest.json" "$work/$file" "$here/../../resources/update-public-key.txt" || die "the update feed did not pass its check"
fi
ditto -x -k "$work/$file" "$work/out"
APP="$work/out/AV Gen.app"
codesign --verify --deep --strict --verbose=2 "$APP" || die "the signature does not verify"
assessment="$(spctl -a -vv -t exec "$APP" 2>&1)" || die "Gatekeeper refuses it: $assessment"
grep -F 'source=Notarized Developer ID' <<< "$assessment" >/dev/null || die "not notarized: $assessment"
xcrun stapler validate "$APP" || die "no stapled ticket"
if codesign -d --entitlements - --xml "$APP" 2>/dev/null | grep -F disable-library-validation >/dev/null; then die "the app would load anyone's library"; fi
"$APP/Contents/MacOS/avgen" --version || die "avgen --version failed"
for key in CFBundleVersion CFBundleShortVersionString; do
    [ "$(plutil -extract "$key" raw -o - "$APP/Contents/Info.plist")" = "$version" ] || die "the app's $key is not $version"
done
[ "$(plutil -extract engine raw -o - "$APP/Contents/Resources/VERSION.json")" = "$version" ] || die "VERSION.json does not say $version"
pkg="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("pkgFile", ""))' "$work/latest.json")"
if [ -z "$pkg" ]; then
    echo "verify-download: note: this build has no double-click installer"
else
    [ "$pkg" = AV-Gen-Installer.pkg ] || die "unexpected package name '$pkg'"
    fetch "$base/$pkg" "$work/$pkg"
    [ "$(shasum -a 256 "$work/$pkg" | awk '{print $1}')" = "$(field pkgSha256)" ] || die "$pkg: sha256 differs from latest.json"
    "$here/check-pkg.sh" "$work/$pkg" "$(field teamId)" || die "$pkg did not pass its check"
    # The same app is inside.
    pkgutil --expand-full "$work/$pkg" "$work/pkg"
    diff -r --no-dereference "$APP" "$work/pkg/app.pkg/Payload/AV Gen.app" >/dev/null || die "the app in $pkg is not the published one"
fi
echo "verify-download: ok: $version, $file${pkg:+ and $pkg}"
