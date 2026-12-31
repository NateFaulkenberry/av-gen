#!/bin/bash
# Puts an avgen you built yourself into an app of its own and tells macOS about it, so that a project package
# (Name.avgen) looks like one file in Finder and opens with a double click. The download does this by being installed.
#
#   tools/self_built_app.sh [--build-dir build/release] [--app "$HOME/Applications/AV Gen.app"]
#
# The app holds a copy of the program, so run this again after each build. Everything else is read from this checkout.
# Nothing is replaced but an app this script made. To take it away, move the app to the Trash.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd -P)"
BUILD="$ROOT/build/release"
APP="$HOME/Applications/AV Gen.app"
MARK="Contents/Resources/self-built"
LSREGISTER=/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister
die() { echo "self_built_app: $*" >&2; exit 1; }

while [ $# -gt 0 ]; do
    case "$1" in
        --build-dir) BUILD="$2"; shift 2 ;;
        --app) APP="$2"; shift 2 ;;
        -h|--help) sed -n '2,9p' "$0"; exit 0 ;;
        *) die "unknown argument '$1'" ;;
    esac
done
BIN="$BUILD/src/avgen"
PLIST="$BUILD/src/generated/avgen-Info.plist"
[ -x "$BIN" ] || die "there is no program at $BIN: build it first"
[ -s "$PLIST" ] || die "there is no $PLIST: build it first"
case "$APP" in *.app) ;; *) die "--app must end in .app" ;; esac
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
# Signed as a whole and only on this Mac (no certificate): the program alone was signed, and the app around it was not.
codesign --force --sign - --identifier "$(plutil -extract CFBundleIdentifier raw "$PLIST")" "$APP"
"$LSREGISTER" -f "$APP"
echo "Made $APP from $BIN."
echo "Double-click a .avgen project to open it there. Run this again after each build."
if [ "$APP" != "/Applications/AV Gen.app" ] && [ -d "/Applications/AV Gen.app" ]; then
    echo "AV Gen is also in Applications, and macOS may choose that one. In Finder: File > Get Info > Open with, then Change All."
fi
