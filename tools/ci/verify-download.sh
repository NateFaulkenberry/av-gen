#!/bin/bash
# Downloads the published build again, as a stranger would, and checks it.
#
#   tools/ci/verify-download.sh <commit>      needs GITHUB_REPOSITORY=owner/name
set -euo pipefail
commit="${1:?usage: verify-download.sh <commit>}"
base="https://github.com/${GITHUB_REPOSITORY:?}/releases/download/preview"
die() { echo "verify-download: FAIL: $*" >&2; exit 1; }
work="$(mktemp -d)"
trap 'rm -rf "${work:?}"' EXIT
fetch() { curl -fsSL --retry 5 --retry-delay 5 --retry-all-errors -o "$2" "$1"; }

fetch "$base/preview.json" "$work/preview.json"
field() { python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))[sys.argv[2]])' "$work/preview.json" "$1"; }
published="$(field commit)"
if [ "$published" != "$commit" ]; then
    echo "verify-download: the release holds $published (a newer build, which its own run checks); nothing to do"
    exit 0
fi
file="$(field file)"
[[ "$file" =~ ^AV-Gen-[0-9]{8}-[0-9a-f]{9}-arm64\.zip$ ]] || die "unexpected archive name '$file'"
fetch "$base/$file" "$work/$file"
[ "$(shasum -a 256 "$work/$file" | awk '{print $1}')" = "$(field sha256)" ] || die "sha256 differs from preview.json"
ditto -x -k "$work/$file" "$work/out"
APP="$work/out/AV Gen.app"
codesign --verify --deep --strict --verbose=2 "$APP" || die "the signature does not verify"
assessment="$(spctl -a -vv -t exec "$APP" 2>&1)" || die "Gatekeeper refuses it: $assessment"
grep -F 'source=Notarized Developer ID' <<< "$assessment" >/dev/null || die "not notarized: $assessment"
xcrun stapler validate "$APP" || die "no stapled ticket"
"$APP/Contents/MacOS/avgen" --version || die "avgen --version failed"
pkg="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("pkgFile", ""))' "$work/preview.json")"
if [ -z "$pkg" ]; then
    echo "verify-download: note: this build has no double-click installer"
else
    [ "$pkg" = AV-Gen-Installer.pkg ] || die "unexpected package name '$pkg'"
    fetch "$base/$pkg" "$work/$pkg"
    [ "$(shasum -a 256 "$work/$pkg" | awk '{print $1}')" = "$(field pkgSha256)" ] || die "$pkg: sha256 differs from preview.json"
    "$(cd "$(dirname "$0")" && pwd -P)/check-pkg.sh" "$work/$pkg" "$(field teamId)" || die "$pkg did not pass its check"
    # The same app is inside.
    pkgutil --expand-full "$work/$pkg" "$work/pkg"
    diff -r "$APP" "$work/pkg/app.pkg/Payload/AV Gen.app" >/dev/null || die "the app in $pkg is not the published one"
fi
echo "verify-download: ok: $file${pkg:+ and $pkg}"
