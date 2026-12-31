#!/bin/bash
# Signs, notarizes and archives the app tools/package_app.sh built, and writes latest.json.
#
#   tools/ci/sign-app.sh <handoff-dir> <out-dir>      <handoff-dir>: unsigned.zip and meta.json
#                                                     <out-dir>: AV-Gen-<date>-<sha9>-arm64.zip and latest.json
#
# AVGEN_SIGN_IDENTITY=-   ad-hoc: no certificate, no Apple, for branches and local tests. latest.json's teamId is
#                         empty, and tools/ci/publish.sh refuses to publish such a build.
# otherwise               Developer ID, hardened runtime, notarized and stapled. Needs, in the environment:
#                           MACOS_APPLICATION_P12 (base64), MACOS_APPLICATION_P12_PASSWORD, MACOS_CODESIGN_IDENTITY,
#                           APPLE_ID, APPLE_APP_PASSWORD, APPLE_TEAM_ID
#                         The certificate goes into a keychain made for this run, which is deleted on exit.
#
# Nothing here prints a secret, and this script must stay free of `set -x`.
set -euo pipefail

HANDOFF="${1:?usage: sign-app.sh <handoff-dir> <out-dir>}"
OUT="${2:?usage: sign-app.sh <handoff-dir> <out-dir>}"
HERE="$(cd "$(dirname "$0")/../.." && pwd -P)"
ENTITLEMENTS="$HERE/cmake/avgen.entitlements"
BUNDLE_ID=com.avgen.avgen
die() { echo "sign-app: FAIL: $*" >&2; exit 1; }
source "$HERE/tools/ci/signing-keychain.sh"

[ -s "$HANDOFF/unsigned.zip" ] && [ -s "$HANDOFF/meta.json" ] || die "no unsigned.zip and meta.json in $HANDOFF"
ADHOC=0
[ "${AVGEN_SIGN_IDENTITY:-}" = - ] && ADHOC=1

WORK="$(mktemp -d "${RUNNER_TEMP:-${TMPDIR:-/tmp}}/avgen-sign.XXXXXX")"
[ -d "$WORK" ] || die "no work folder"
KEYCHAIN="$WORK/signing.keychain-db"
cleanup() {
    if [ -f "$KEYCHAIN" ]; then
        security delete-keychain "$KEYCHAIN" >/dev/null 2>&1 || true
    fi
    rm -rf "${WORK:?}"
}
trap cleanup EXIT

SIGN_ARGS=(--force --options runtime)
if [ "$ADHOC" = 1 ]; then
    SIGN_ARGS+=(--sign - --timestamp=none)
else
    for name in MACOS_APPLICATION_P12 MACOS_APPLICATION_P12_PASSWORD MACOS_CODESIGN_IDENTITY APPLE_ID \
                APPLE_APP_PASSWORD APPLE_TEAM_ID; do
        [ -n "${!name:-}" ] || die "$name is not set"
    done
    open_signing_keychain application
    SIGN_ARGS+=(--sign "$MACOS_CODESIGN_IDENTITY" --keychain "$KEYCHAIN" --timestamp)
fi

ditto -x -k "$HANDOFF/unsigned.zip" "$WORK/app"
APP="$WORK/app/AV Gen.app"
[ -x "$APP/Contents/MacOS/avgen" ] || die "unsigned.zip holds no AV Gen.app"

# An ad-hoc signature has no team, and a hardened app loads libraries of its own team only. So the rehearsal, and only it, may load
# any. A real signing that carried this would let anyone's library into the app.
LOOSE=com.apple.security.cs.disable-library-validation
if [ "$ADHOC" = 1 ]; then
    cp "$ENTITLEMENTS" "$WORK/adhoc.entitlements"
    /usr/libexec/PlistBuddy -c "Add :$LOOSE bool true" "$WORK/adhoc.entitlements"
    ENTITLEMENTS="$WORK/adhoc.entitlements"
fi

# Inside out, never --deep: Sparkle's two programs and the framework, the other programs, then the bundle, which signs avgen and seals everything else.
SPARKLE="$APP/Contents/Frameworks/Sparkle.framework"
for part in Versions/B/Autoupdate Versions/B/Updater.app ""; do
    codesign "${SIGN_ARGS[@]}" "$SPARKLE${part:+/$part}"
done
for program in "$APP/Contents/MacOS/"*; do
    [ "$(basename "$program")" = avgen ] && continue
    codesign "${SIGN_ARGS[@]}" --identifier "$BUNDLE_ID.$(basename "$program")" "$program"
done
codesign "${SIGN_ARGS[@]}" --identifier "$BUNDLE_ID" --entitlements "$ENTITLEMENTS" "$APP"
codesign --verify --deep --strict --verbose=2 "$APP"
if [ "$ADHOC" = 0 ] && codesign -d --entitlements - --xml "$APP" 2>/dev/null | grep -F "$LOOSE" >/dev/null; then die "the app would load anyone's library"; fi

TEAM=""
if [ "$ADHOC" = 0 ]; then
    ditto -c -k --keepParent "$APP" "$WORK/submit.zip"
    NOTARY=(--apple-id "$APPLE_ID" --password "$APPLE_APP_PASSWORD" --team-id "$APPLE_TEAM_ID")
    echo "sign-app: submitting to Apple's notary service"
    xcrun notarytool submit "$WORK/submit.zip" "${NOTARY[@]}" --wait --timeout 30m --output-format json > "$WORK/notary.json" \
        || { cat "$WORK/notary.json"; die "notarytool did not finish"; }
    status="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("status",""))' "$WORK/notary.json")"
    if [ "$status" != Accepted ]; then
        id="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("id",""))' "$WORK/notary.json")"
        [ -n "$id" ] && xcrun notarytool log "$id" "${NOTARY[@]}" || true
        die "Apple answered '$status', not Accepted"
    fi
    xcrun stapler staple "$APP"
    xcrun stapler validate "$APP"
    TEAM="$(codesign -dvv "$APP" 2>&1 | sed -n 's/^TeamIdentifier=//p')"
    [ "$TEAM" = "$APPLE_TEAM_ID" ] || die "the app's team is '$TEAM', not APPLE_TEAM_ID's"
fi

field() { python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))[sys.argv[2]])' "$HANDOFF/meta.json" "$1"; }
stamp="$(field stamp)"; commit="$(field commit)"
[[ "$stamp" =~ ^[0-9]{8}$ && "$commit" =~ ^[0-9a-f]{40}$ ]] || die "unexpected meta.json"
ARCHIVE="AV-Gen-$stamp-${commit:0:9}-arm64.zip"
mkdir -p "$OUT"
# After stapling, so a copy unzipped by a person carries its ticket. Built aside, then moved over any earlier one.
(cd "$WORK/app" && ditto -c -k --keepParent "AV Gen.app" "$WORK/$ARCHIVE")
mv -f "$WORK/$ARCHIVE" "$OUT/$ARCHIVE"
python3 - "$HANDOFF/meta.json" "$OUT/latest.json" "$OUT/$ARCHIVE" "$TEAM" \
    "$(plutil -extract CFBundleVersion raw -o - "$APP/Contents/Info.plist")" <<'PY'
import hashlib, json, os, sys
meta_file, out, archive, team, build = sys.argv[1:]
meta = json.load(open(meta_file))
digest = hashlib.sha256(open(archive, "rb").read()).hexdigest()
manifest = {"version": meta["version"], "commit": meta["commit"], "date": meta["date"], "file": os.path.basename(archive),
            "size": os.path.getsize(archive), "sha256": digest, "minMacOS": meta["minMacOS"], "teamId": team,
            "build": build}
with open(out, "w") as f:
    json.dump(manifest, f, indent=2)
    f.write("\n")
PY
cat "$OUT/latest.json"
echo "sign-app: $([ "$ADHOC" = 1 ] && echo 'ad-hoc signed (not publishable)' || echo 'signed, notarized and stapled'): $OUT/$ARCHIVE"
