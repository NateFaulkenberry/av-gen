#!/bin/bash
# Puts an avgen you built yourself into an app of its own and tells macOS about it, so that a project package
# (Name.avgen) looks like one file in Finder and opens with a double click. The download does this by being installed.
#
#   tools/self_built_app.sh [--build-dir build/release] [--app "$HOME/Applications/AV Gen.app"] [--sign]
#
# macOS keeps what you allowed (Documents, the microphone) for an app it knows by its signature. Without a certificate every
# build is a new app to it, and it asks again. --sign signs with your own Developer ID Application certificate, if this Mac
# has one, so that it asks once. Only the signature on this Mac changes: nothing is sent to Apple.
#
# The app holds a copy of the program, so run this again after each build. Everything else is read from this checkout.
# Nothing is replaced but an app this script made. To take it away, move the app to the Trash.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd -P)"
BUILD="$ROOT/build/release"
APP="$HOME/Applications/AV Gen.app"
SIGN=-
MARK="Contents/Resources/self-built"
LSREGISTER=/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister
die() { echo "self_built_app: $*" >&2; exit 1; }

while [ $# -gt 0 ]; do
    case "$1" in
        --build-dir) BUILD="$2"; shift 2 ;;
        --app) APP="$2"; shift 2 ;;
        --sign) SIGN=own; shift ;;
        -h|--help) sed -n '2,12p' "$0"; exit 0 ;;
        *) die "unknown argument '$1'" ;;
    esac
done
BIN="$BUILD/src/avgen"
PLIST="$BUILD/src/generated/avgen-Info.plist"
[ -x "$BIN" ] || die "there is no program at $BIN: build it first"
[ -s "$PLIST" ] || die "there is no $PLIST: build it first"
case "$APP" in *.app) ;; *) die "--app must end in .app" ;; esac
if [ "$SIGN" = own ]; then
    # By its number: two certificates can have the same name, and after a renewal they do. Any of one team will do.
    SIGN="$(security find-identity -v -p codesigning | awk '/"Developer ID Application: / && !id { id = $2 } END { print id }')"
    [ -n "$SIGN" ] || die "there is no Developer ID Application certificate on this Mac: leave out --sign"
fi
if [ -e "$APP" ] && [ ! -e "$APP/$MARK" ]; then
    die "$APP is there already and this script did not make it. Choose another place with --app"
fi
if [ -d "$APP" ] && pgrep -f "$APP/Contents/MacOS/avgen" >/dev/null; then
    die "$APP is open: quit it first"
fi

mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
cp "$PLIST" "$APP/Contents/Info.plist"
cp "$ROOT/resources/app-icon/Assets.car" "$ROOT/resources/app-icon/AVGen.icns" "$APP/Contents/Resources/"
: > "$APP/$MARK"
# Beside its place and then into it: a copy cut off half-way is never the program.
cp "$BIN" "$APP/Contents/MacOS/.avgen.new"
mv -f "$APP/Contents/MacOS/.avgen.new" "$APP/Contents/MacOS/avgen"
# Signed as a whole and only on this Mac: the program alone was signed, and the app around it was not.
codesign --force --sign "$SIGN" --timestamp=none --identifier "$(plutil -extract CFBundleIdentifier raw "$PLIST")" "$APP" \
    || die "macOS did not sign $APP. Run this again; if it asks whether codesign may use your key, choose Always Allow"
"$LSREGISTER" -f "$APP"
echo "Made $APP from $BIN."
echo "Double-click a .avgen project to open it there. Run this again after each build."
if [ "$APP" != "/Applications/AV Gen.app" ] && [ -d "/Applications/AV Gen.app" ]; then
    echo "AV Gen is also in Applications, and macOS may choose that one. In Finder: File > Get Info > Open with, then Change All."
fi
