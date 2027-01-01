#!/bin/bash
# Builds "AV Gen.app", the ready-built download, unsigned (the engine/API package is tools/package_poc.sh).
#
#   tools/package_app.sh --out <dir> [--jobs N] [--build-dir <dir>] [--require-music]
#
# <dir> (outside every git checkout, and without an earlier run's stage/ or handoff/) receives stage/AV Gen.app, and
# handoff/unsigned.zip + handoff/meta.json, which tools/ci/sign-app.sh turns into the signed, notarized archive and
# latest.json. Signing is not done here.
#
# The app carries the Beat This! beat model when models/beat_this holds it (tools/models/fetch_beat_this.py), and Apple's
# music analysis helper when the macOS SDK is 27 or newer. It works without either. --require-music makes a package
# without both an error; the published download is built with it.
#
# Steps, each of which fails the script:
#   1. configure and build `avgen` in build/package-app with -DAVGEN_PACKAGE_APP=ON -DAVGEN_DEV_SOURCE_PATHS=OFF
#      -DAVGEN_BUILD_TESTS=OFF -DAVGEN_BUNDLE_ID=com.avgen.avgen, without Open Image Denoise;
#   2. `cmake --install` (cmake/Install.cmake and InstallApp.cmake are the layout);
#   3. the allow-list: every file is one the build made, a byte-for-byte copy of a file git tracks, or the beat model
#      with the weights the app accepts, or a file of the pinned Sparkle release. A developer's
#      assets/ holds purchased packs, and this is the check that they cannot ride along;
#   4. no source root, CPM cache or home directory in the programs, and only system libraries;
#   5. macOS 26.0, and a copy in a folder of its own, with a scrubbed environment, finds all its files.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd -P)"
OUT=""
JOBS=4
REQUIRE_MUSIC=0
BUILD="$ROOT/build/package-app"
while [ $# -gt 0 ]; do
    case "$1" in
        --out) OUT="$2"; shift 2 ;;
        --jobs) JOBS="$2"; shift 2 ;;
        --build-dir) BUILD="$2"; shift 2 ;;
        --require-music) REQUIRE_MUSIC=1; shift ;;
        -h|--help) sed -n '2,24p' "$0"; exit 0 ;;
        *) echo "package_app: unknown argument '$1'" >&2; exit 2 ;;
    esac
done
[ -n "$OUT" ] || { echo "package_app: pass --out <dir> (outside every checkout)" >&2; exit 2; }
mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd -P)"
if git -C "$OUT" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    echo "package_app: --out $OUT is inside a git checkout; a package never goes into a repository" >&2
    exit 2
fi

step() { printf '\n== %s\n' "$*"; }
die() { echo "package_app: FAIL: $*" >&2; exit 1; }

STAGE="$OUT/stage"
APP="$STAGE/AV Gen.app"
RES="$APP/Contents/Resources"
# This script removes nothing under --out: an earlier run's output is the caller's to clear.
[ ! -e "$STAGE" ] && [ ! -e "$OUT/handoff" ] || die "$OUT already holds stage/ or handoff/; pass an empty --out"
if [ -n "$(git -C "$ROOT" status --porcelain --untracked-files=no)" ]; then
    echo "package_app: WARNING: the tree has uncommitted changes; VERSION.json will say dirty" >&2
fi

step "1. configure and build ($BUILD)"
CPM_ARGS=()
[ -n "${CPM_SOURCE_CACHE:-}" ] && CPM_ARGS=("-DCPM_SOURCE_CACHE=$CPM_SOURCE_CACHE")
cmake -S "$ROOT" -B "$BUILD" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DAVGEN_PACKAGE_APP=ON \
    -DAVGEN_DEV_SOURCE_PATHS=OFF \
    -DAVGEN_BUILD_TESTS=OFF \
    -DAVGEN_BUNDLE_ID=com.avgen.avgen \
    -DAVGEN_CODESIGN_IDENTITY= \
    -DAVGEN_PATHTRACE_DENOISE=OFF \
    "${CPM_ARGS[@]+"${CPM_ARGS[@]}"}"
grep -q '^AVGEN_DEV_SOURCE_PATHS:BOOL=OFF$' "$BUILD/CMakeCache.txt" || die "AVGEN_DEV_SOURCE_PATHS is not OFF in $BUILD"
cmake --build "$BUILD" --target avgen -j "$JOBS"
if grep -q 'AVGEN_SOURCE_DIR\|AVGEN_SHADER_SOURCE_DIR' "$BUILD/compile_commands.json"; then
    die "a compile command still defines AVGEN_SOURCE_DIR or AVGEN_SHADER_SOURCE_DIR"
fi

step "2. install into $STAGE"
cmake --install "$BUILD" --prefix "$STAGE"
# The version is the program's own (0.3.142, ADR-3415), and it is also the number macOS and the double-click installer
# compare: a later commit of main always has a higher one. They take digits only, so "+local" stays out.
version="$(plutil -extract engine raw -o - "$RES/VERSION.json")"
number="${version%%+*}"
[[ "$number" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || die "unexpected version '$version'"
for key in CFBundleVersion CFBundleShortVersionString; do
    plutil -replace "$key" -string "$number" "$APP/Contents/Info.plist"
done
# Where updates come from and what they must be signed with (ADR-3417). Only here, so a copy built from source has none of it.
# Without the public key the app says that updates are not set up yet, and does nothing.
python3 - "$APP/Contents/Info.plist" "$ROOT/resources/update-public-key.txt" <<'PY'
import base64, os, plistlib, sys
path, key_file = sys.argv[1:]
info = plistlib.load(open(path, "rb"))
info.update({
    "SUFeedURL": "https://github.com/NateFaulkenberry/av-gen/releases/latest/download/appcast.xml",
    "SUVerifyUpdateBeforeExtraction": True,
    "SURequireSignedFeed": True,
    "SURequireFeedBundleIdentifier": True,
    "SUSignedFeedFailureExpirationInterval": 0,
    "SUAllowsPackageUpdates": False,
    "SUEnableAutomaticChecks": False,  # when to look is AV Gen's own decision
    "SUEnableSystemProfiling": False,
})
if os.path.exists(key_file):
    key = open(key_file).read().strip()
    if len(base64.b64decode(key, validate=True)) != 32:
        sys.exit("package_app: FAIL: resources/update-public-key.txt is not an Ed25519 public key")
    info["SUPublicEDKey"] = key
else:
    print("  note: no resources/update-public-key.txt; this app does not update itself")
plistlib.dump(info, open(path, "wb"))
PY
[ "$version" = "$number" ] || echo "package_app: WARNING: version $version cannot be published (cmake/GitRevision.cmake says why)" >&2

python3 "$ROOT/tools/ci/whats_new.py" > "$RES/whats-new.json" # Help > What's New (ADR-3418)

step "3. allow-list"
bad=0
[ "$(ls -A "$STAGE")" = "AV Gen.app" ] || die "something was installed beside AV Gen.app: $(ls -A "$STAGE")"
SPARKLE="$(sed -n 's/^AVGEN_SPARKLE_DIR:INTERNAL=//p' "$BUILD/CMakeCache.txt")"
[ -d "$SPARKLE/Sparkle.framework" ] || die "no Sparkle in $BUILD"
links="$(cd "$APP/Contents" && find . -type l -exec sh -c 'echo "$1 -> $(readlink "$1")"' _ {} \; | LC_ALL=C sort)"
F=./Frameworks/Sparkle.framework
[ "$links" = "$F/Autoupdate -> Versions/Current/Autoupdate
$F/Resources -> Versions/Current/Resources
$F/Sparkle -> Versions/Current/Sparkle
$F/Updater.app -> Versions/Current/Updater.app
$F/Versions/Current -> B" ] || die "links in the app other than Sparkle's own: $links"
while IFS= read -r -d '' f; do
    rel="${f#"$APP"/Contents/}"
    src=""
    case "$rel" in
        Info.plist|MacOS/avgen|MacOS/avgen_apple_music|Resources/VERSION.json|Resources/THIRD-PARTY.md) continue ;;
        Resources/shaders/*) src="shaders/${rel#Resources/shaders/}" ;;
        Resources/schemas/*) src="schemas/${rel#Resources/schemas/}" ;;
        Resources/docs/api/*) src="docs/api/${rel#Resources/docs/api/}" ;;
        Resources/docs/install.md) src="docs/install.md" ;;
        Resources/help/*) src="docs/help/${rel#Resources/help/}" ;;
        Resources/studio-plugin/*) src="resources/studio-plugin/${rel#Resources/studio-plugin/}" ;;
        Resources/looks/*) src="resources/looks/${rel#Resources/looks/}" ;;
        Resources/assets/manifest.json|Resources/assets/kenney/*|Resources/assets/quaternius/*) src="${rel#Resources/}" ;;
        Resources/Assets.car|Resources/AVGen.icns) src="resources/app-icon/${rel#Resources/}" ;;
        Resources/LICENSE) src="LICENSE" ;;
        Resources/models/beat_this/beat_this_model.json|Resources/models/beat_this/LICENSE-beat_this.txt|\
        Resources/models/beat_this/BeatThis.mlmodelc/coremldata.bin|\
        Resources/models/beat_this/BeatThis.mlmodelc/analytics/coremldata.bin|\
        Resources/models/beat_this/BeatThis.mlmodelc/metadata.json|\
        Resources/models/beat_this/BeatThis.mlmodelc/model.mil|\
        Resources/models/beat_this/BeatThis.mlmodelc/weights/weight.bin)
            # Fetched, never tracked: compared with the fetched folder here, and its weights with the pin below.
            cmp -s "$ROOT/${rel#Resources/}" "$f" || { echo "  differs from the fetched model: $rel"; bad=1; }
            continue ;;
        Resources/install.sh) src="install.sh" ;;
        Frameworks/Sparkle.framework/Versions/B/*) # pinned by checksum (cmake/Sparkle.cmake), not tracked
            cmp -s "$SPARKLE/${rel#Frameworks/}" "$f" || { echo "  differs from the pinned Sparkle: $rel"; bad=1; }
            continue ;;
        Resources/whats-new.json)
            python3 "$ROOT/tools/ci/whats_new.py" | cmp -s - "$f" || { echo "  not the list of this commit: $rel"; bad=1; }
            continue ;;
        *) echo "  not in the layout: $rel"; bad=1; continue ;;
    esac
    git -C "$ROOT" ls-files --error-unmatch -- "$src" >/dev/null 2>&1 || { echo "  not a tracked file: $rel"; bad=1; }
    cmp -s "$ROOT/$src" "$f" || { echo "  differs from the tracked file: $rel"; bad=1; }
done < <(find "$APP" -type f -print0)
[ "$bad" = 0 ] || die "the app has files outside the layout (cmake/InstallApp.cmake)"
for need in Info.plist MacOS/avgen Resources/VERSION.json Resources/whats-new.json Resources/THIRD-PARTY.md Resources/LICENSE \
            Frameworks/Sparkle.framework/Versions/B/{Sparkle,Autoupdate,Updater.app/Contents/MacOS/Updater,Resources/Info.plist} \
            Resources/Assets.car Resources/AVGen.icns \
            Resources/docs/api/README.md Resources/schemas/tool-catalogue.json \
            Resources/studio-plugin/.claude-plugin/plugin.json Resources/assets/manifest.json; do
    [ -s "$APP/Contents/$need" ] || die "missing from the app: $need"
done
[ "$(plutil -extract CFBundleDocumentTypes.0.LSItemContentTypes.0 raw "$APP/Contents/Info.plist")" = com.avgen.project ] \
    || die "Info.plist does not say that .avgen projects open in this app"
MODEL="$RES/models/beat_this"
if [ -e "$MODEL" ]; then
    for need in beat_this_model.json LICENSE-beat_this.txt BeatThis.mlmodelc/weights/weight.bin; do
        [ -s "$MODEL/$need" ] || die "missing beside the Beat This! model: $need"
    done
    pin="$(sed -n 's/.*kShippedWeightsSha256 = "\([0-9a-f]*\)".*/\1/p' "$ROOT/src/music/providers/beat_this_model.hpp")"
    [ "$(shasum -a 256 "$MODEL/BeatThis.mlmodelc/weights/weight.bin" | cut -d' ' -f1)" = "$pin" ] \
        || die "the Beat This! weights are not the ones the app accepts"
    grep -q '^## Beat This! (model weights' "$RES/THIRD-PARTY.md" || die "THIRD-PARTY.md has no Beat This! licence"
    echo "  ok: the Beat This! model, with its licence"
elif [ "$REQUIRE_MUSIC" = 1 ]; then
    die "no Beat This! model in the app (tools/models/fetch_beat_this.py writes models/beat_this)"
else
    echo "  note: no Beat This! model in this app; song analysis uses the engine's own beats"
fi
if [ ! -x "$APP/Contents/MacOS/avgen_apple_music" ]; then
    [ "$REQUIRE_MUSIC" = 0 ] || die "no avgen_apple_music in the app (it needs the macOS 27 SDK: Xcode 27)"
    echo "  note: no Apple music helper in this app; song analysis uses the engine's own sections and key"
fi
nshaders="$(find "$RES/shaders" -name '*.wgsl' | wc -l | tr -d ' ')"
nsrc="$(find "$ROOT/shaders" -name '*.wgsl' -not -path "$ROOT/tests/fixtures/shader-layers/*" | wc -l | tr -d ' ')"
[ "$nshaders" = "$nsrc" ] || die "the app has $nshaders shaders; shaders/ has $nsrc"
nlooks="$(find "$RES/looks" -name '*.json' 2>/dev/null | wc -l | tr -d ' ')"
ntracked="$(git -C "$ROOT" ls-files 'resources/looks/*.json' | wc -l | tr -d ' ')"
[ "$nlooks" != 0 ] && [ "$nlooks" = "$ntracked" ] || die "the app has $nlooks looks; resources/looks tracks $ntracked"
# The notices name the program by its place in this package, not the engine package's.
if grep -n 'bin/avgen' "$RES/THIRD-PARTY.md"; then die "THIRD-PARTY.md names bin/avgen; the app has Contents/MacOS/avgen"; fi
echo "  ok: $(find "$APP" -type f | wc -l | tr -d ' ') files, $nshaders shaders, $nlooks looks"

# Scratch of this run's own, under the system temporary folder; macOS clears it.
SCRATCH="$(mktemp -d -t avgen-package-app)"

step "4. strings and libraries"
STRINGS="$SCRATCH/strings.txt"
for program in "$APP/Contents/MacOS/"*; do
    # The Dawn prebuilt's CI paths are Google's, and on a hosted runner they begin with our own $HOME.
    # "/Users/" with nothing after it is text the export looks for (src/app/project_export.cpp); a path has a name after it.
    # "/Users/Shared/Adobe" is Adobe's folder on every Mac (src/ai/art_sandbox.cpp): that exact line, nothing under it.
    strings -a "$program" | sed -e 's|/Users/runner/work/dawn/|<dawn>/|g' -e '/^\/Users\/$/d' \
        -e '/^\/Users\/Shared\/Adobe$/d' > "$STRINGS"
    for needle in "$ROOT" "$(dirname "$ROOT")" "$HOME" ${CPM_SOURCE_CACHE:+"$CPM_SOURCE_CACHE"} /Users/; do
        if grep -F -- "$needle" "$STRINGS" | head -5 | grep .; then
            die "$(basename "$program") contains '$needle'"
        fi
    done
    nonsys="$(otool -L "$program" | tail -n +2 | awk '$1 !~ "^/usr/lib/" && $1 !~ "^/System/" {print $1}')"
    [ "$(basename "$program")" != avgen ] || nonsys="$(grep -vx '@rpath/Sparkle.framework/Versions/B/Sparkle' <<< "$nonsys" || true)"
    [ -z "$nonsys" ] || die "$(basename "$program") links non-system libraries: $nonsys"
    echo "  ok: $(basename "$program")"
done

step "5. run a copy, in a folder of its own, with a scrubbed environment"
minos="$(otool -l "$APP/Contents/MacOS/avgen" | awk '/LC_BUILD_VERSION/{f=1} f && $1=="minos"{print $2; exit}')"
[ "$minos" = 26.0 ] || die "avgen needs macOS $minos; the package and the installer say 26.0"
helper="$APP/Contents/MacOS/avgen_apple_music"
if [ -x "$helper" ]; then
    # Newer than the app's floor on purpose: it is a program of its own, and on macOS 26 the app never starts it.
    helper_minos="$(otool -l "$helper" | awk '/LC_BUILD_VERSION/{f=1} f && $1=="minos"{print $2; exit}')"
    [ "$helper_minos" = 27.0 ] || die "avgen_apple_music needs macOS $helper_minos; the app starts it from 27.0"
    ! otool -L "$APP/Contents/MacOS/avgen" | grep -q MusicUnderstanding \
        || die "avgen itself links MusicUnderstanding: it would not start on macOS 26"
fi
plutil -lint "$APP/Contents/Info.plist" >/dev/null || die "Info.plist does not parse"
cp -R "$APP" "$SCRATCH/"
mkdir -p "$SCRATCH/home"
BIN="$SCRATCH/AV Gen.app/Contents/MacOS/avgen"
probe() { (cd / && env -i HOME="$SCRATCH/home" PATH=/usr/bin:/bin "$BIN" "$@"); }
probe --version || die "--version failed"
probe --describe version | cmp - "$RES/VERSION.json" || die "--describe version differs from VERSION.json"
probe --check-install > "$SCRATCH/found.json" || { cat "$SCRATCH/found.json"; die "the app does not find its own files (--check-install)"; }
cat "$SCRATCH/found.json"
if [ -e "$MODEL" ]; then
    grep -q '"beatModel": "..*"' "$SCRATCH/found.json" || die "the app does not accept the beat model it carries"
fi
cat "$RES/VERSION.json"

step "6. hand-off"
mkdir -p "$OUT/handoff"
# The commit's date in UTC: compact in the archive's name, plain text in latest.json.
python3 - "$RES/VERSION.json" "$OUT/handoff/meta.json" "$(git -C "$ROOT" rev-parse HEAD)" \
    "$(TZ=UTC git -C "$ROOT" show -s --date=format-local:%Y%m%d --format=%cd HEAD)" \
    "$(LC_ALL=C TZ=UTC git -C "$ROOT" show -s --date='format-local:%-d %b %Y' --format=%cd HEAD)" <<'PY'
import json, sys
version_file, out, commit, stamp, date = sys.argv[1:]
meta = {"version": json.load(open(version_file))["engine"], "commit": commit, "stamp": stamp, "date": date,
        "minMacOS": "26.0"}
json.dump(meta, open(out, "w"), indent=2)
PY
(cd "$STAGE" && ditto -c -k --keepParent "AV Gen.app" "$OUT/handoff/unsigned.zip")
echo "app:      $APP"
echo "hand-off: $OUT/handoff"
