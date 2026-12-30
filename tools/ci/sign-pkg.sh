#!/bin/bash
# Makes the double-click installer, AV-Gen-Installer.pkg, from the app tools/ci/sign-app.sh signed, signs and notarizes it,
# and adds it to preview.json.
#
#   tools/ci/sign-pkg.sh <handoff-dir> <signed-dir>      <handoff-dir>: meta.json
#                                                        <signed-dir>: sign-app.sh's output; the package goes beside it
#
# AVGEN_SIGN_IDENTITY=-   no certificate, no Apple, for branches and local tests. preview.json's pkgTeamId is empty, and
#                         tools/ci/publish-preview.sh refuses to publish such a package.
# otherwise               Needs, in the environment: MACOS_INSTALLER_P12 (base64), MACOS_INSTALLER_P12_PASSWORD,
#                         MACOS_INSTALLER_IDENTITY ("Developer ID Installer: ..."), APPLE_ID, APPLE_APP_PASSWORD, APPLE_TEAM_ID.
#                         The certificate goes into a keychain made for this run, which is deleted on exit.
#
# Nothing here prints a secret, and this script must stay free of `set -x`.
set -euo pipefail

HANDOFF="${1:?usage: sign-pkg.sh <handoff-dir> <signed-dir>}"
OUT="${2:?usage: sign-pkg.sh <handoff-dir> <signed-dir>}"
HERE="$(cd "$(dirname "$0")" && pwd -P)"
NAME=AV-Gen-Installer.pkg
die() { echo "sign-pkg: FAIL: $*" >&2; exit 1; }
[ -s "$HANDOFF/meta.json" ] && [ -s "$OUT/preview.json" ] || die "no meta.json in $HANDOFF or no preview.json in $OUT (sign-app.sh runs first)"
field() { python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))[sys.argv[2]])' "$OUT/preview.json" "$1"; }

WORK="$(mktemp -d "${RUNNER_TEMP:-${TMPDIR:-/tmp}}/avgen-sign-pkg.XXXXXX")"
[ -d "$WORK" ] || die "no work folder"
KEYCHAIN="$WORK/signing.keychain-db"
cleanup() {
    if [ -f "$KEYCHAIN" ]; then
        security delete-keychain "$KEYCHAIN" >/dev/null 2>&1 || true
    fi
    rm -rf "${WORK:?}"
}
trap cleanup EXIT

archive="$OUT/$(field file)"
[ "$(shasum -a 256 "$archive" | awk '{print $1}')" = "$(field sha256)" ] || die "the archive is not the one preview.json names"
ditto -x -k "$archive" "$WORK/app"
APP="$WORK/app/AV Gen.app"

TEAM=""
if [ "${AVGEN_SIGN_IDENTITY:-}" = - ]; then
    "$HERE/build-pkg.sh" "$APP" "$HANDOFF/meta.json" "$WORK/$NAME"
else
    for name in MACOS_INSTALLER_P12 MACOS_INSTALLER_P12_PASSWORD MACOS_INSTALLER_IDENTITY APPLE_ID APPLE_APP_PASSWORD APPLE_TEAM_ID; do
        [ -n "${!name:-}" ] || die "$name is not set"
    done
    # Only the finished app goes in: signed by us, with Apple's ticket.
    [ "$(field teamId)" = "$APPLE_TEAM_ID" ] || die "the app in the archive is not signed by APPLE_TEAM_ID's team"
    xcrun stapler validate "$APP" || die "the app in the archive has no stapled ticket"
    "$HERE/build-pkg.sh" "$APP" "$HANDOFF/meta.json" "$WORK/unsigned.pkg"

    PASSWORD="$(openssl rand -base64 24)"
    security create-keychain -p "$PASSWORD" "$KEYCHAIN"
    security set-keychain-settings -lut 3600 "$KEYCHAIN"
    security unlock-keychain -p "$PASSWORD" "$KEYCHAIN"
    printf '%s' "$MACOS_INSTALLER_P12" | base64 --decode > "$WORK/installer.p12"
    security import "$WORK/installer.p12" -k "$KEYCHAIN" -P "$MACOS_INSTALLER_P12_PASSWORD" -T /usr/bin/productsign >/dev/null
    rm -f "${WORK:?}/installer.p12"
    security set-key-partition-list -S apple-tool:,apple: -s -k "$PASSWORD" "$KEYCHAIN" >/dev/null
    security list-keychains -d user -s "$KEYCHAIN" $(security list-keychains -d user | tr -d '"')
    security find-identity -v "$KEYCHAIN" | grep -F -- "$MACOS_INSTALLER_IDENTITY" | grep -F 'Developer ID Installer: ' >/dev/null \
        || die "the certificate in MACOS_INSTALLER_P12 gives no valid Developer ID Installer identity named as MACOS_INSTALLER_IDENTITY says"
    productsign --sign "$MACOS_INSTALLER_IDENTITY" --keychain "$KEYCHAIN" --timestamp "$WORK/unsigned.pkg" "$WORK/$NAME"

    NOTARY=(--apple-id "$APPLE_ID" --password "$APPLE_APP_PASSWORD" --team-id "$APPLE_TEAM_ID")
    echo "sign-pkg: submitting to Apple's notary service"
    xcrun notarytool submit "$WORK/$NAME" "${NOTARY[@]}" --wait --timeout 30m --output-format json > "$WORK/notary.json" \
        || { cat "$WORK/notary.json"; die "notarytool did not finish"; }
    status="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("status",""))' "$WORK/notary.json")"
    if [ "$status" != Accepted ]; then
        id="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("id",""))' "$WORK/notary.json")"
        [ -n "$id" ] && xcrun notarytool log "$id" "${NOTARY[@]}" || true
        die "Apple answered '$status', not Accepted"
    fi
    xcrun stapler staple "$WORK/$NAME"
    "$HERE/check-pkg.sh" "$WORK/$NAME" "$APPLE_TEAM_ID"
    TEAM="$APPLE_TEAM_ID"
fi

mv -f "$WORK/$NAME" "$OUT/$NAME"
python3 - "$OUT/preview.json" "$OUT/$NAME" "$TEAM" <<'PY'
import hashlib, json, os, sys
manifest_file, package, team = sys.argv[1:]
manifest = json.load(open(manifest_file))
manifest.update(pkgFile=os.path.basename(package), pkgSize=os.path.getsize(package),
                pkgSha256=hashlib.sha256(open(package, "rb").read()).hexdigest(), pkgTeamId=team)
with open(manifest_file, "w") as f:
    json.dump(manifest, f, indent=2)
    f.write("\n")
PY
echo "sign-pkg: $([ -z "$TEAM" ] && echo 'not signed (not publishable)' || echo 'signed, notarized and stapled'): $OUT/$NAME"
