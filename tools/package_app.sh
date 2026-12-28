#!/bin/bash
# Builds "AV Gen.app", the ready-built download, unsigned (the engine/API package is tools/package_poc.sh).
#
#   tools/package_app.sh --out <dir> [--jobs N] [--build-dir <dir>]
#
# <dir> (outside every git checkout, and without an earlier run's stage/ or handoff/) receives stage/AV Gen.app, and
# handoff/unsigned.zip + handoff/meta.json, which tools/ci/sign-app.sh turns into the signed, notarized archive and
# preview.json. Signing is not done here.
#
# Steps, each of which fails the script:
#   1. configure and build `avgen` in build/package-app with -DAVGEN_PACKAGE_APP=ON -DAVGEN_DEV_SOURCE_PATHS=OFF
#      -DAVGEN_BUILD_TESTS=OFF -DAVGEN_BUNDLE_ID=com.avgen.avgen, without Open Image Denoise;
#   2. `cmake --install` (cmake/Install.cmake and InstallApp.cmake are the layout);
#   3. the allow-list: every file is one the build made, or a byte-for-byte copy of a file git tracks. A developer's
#      assets/ holds purchased packs, and this is the check that they cannot ride along;
#   4. no source root, CPM cache or home directory in the programs, and only system libraries;
#   5. macOS 26.0, and a copy in a folder of its own, with a scrubbed environment, finds all its files.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd -P)"
OUT=""
JOBS=4
BUILD="$ROOT/build/package-app"
while [ $# -gt 0 ]; do
    case "$1" in
        --out) OUT="$2"; shift 2 ;;
        --jobs) JOBS="$2"; shift 2 ;;
        --build-dir) BUILD="$2"; shift 2 ;;
        -h|--help) sed -n '2,19p' "$0"; exit 0 ;;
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

step "3. allow-list"
bad=0
[ "$(ls -A "$STAGE")" = "AV Gen.app" ] || die "something was installed beside AV Gen.app: $(ls -A "$STAGE")"
links="$(find "$APP" -type l)"
[ -z "$links" ] || die "symlinks in the app: $links"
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
        Resources/LICENSE) src="LICENSE" ;;
        Resources/install.sh) src="install.sh" ;;
        *) echo "  not in the layout: $rel"; bad=1; continue ;;
    esac
    git -C "$ROOT" ls-files --error-unmatch -- "$src" >/dev/null 2>&1 || { echo "  not a tracked file: $rel"; bad=1; }
    cmp -s "$ROOT/$src" "$f" || { echo "  differs from the tracked file: $rel"; bad=1; }
done < <(find "$APP" -type f -print0)
[ "$bad" = 0 ] || die "the app has files outside the layout (cmake/InstallApp.cmake)"
for need in Info.plist MacOS/avgen Resources/VERSION.json Resources/THIRD-PARTY.md Resources/LICENSE \
            Resources/docs/api/README.md Resources/schemas/tool-catalogue.json \
            Resources/studio-plugin/.claude-plugin/plugin.json Resources/assets/manifest.json; do
    [ -s "$APP/Contents/$need" ] || die "missing from the app: $need"
done
nshaders="$(find "$RES/shaders" -name '*.wgsl' | wc -l | tr -d ' ')"
nsrc="$(find "$ROOT/shaders" -name '*.wgsl' -not -path "$ROOT/shaders/examples/*" | wc -l | tr -d ' ')"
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
    strings -a "$program" | sed 's|/Users/runner/work/dawn/|<dawn>/|g' > "$STRINGS"
    for needle in "$ROOT" "$(dirname "$ROOT")" "$HOME" ${CPM_SOURCE_CACHE:+"$CPM_SOURCE_CACHE"} /Users/; do
        if grep -F -- "$needle" "$STRINGS" | head -5 | grep .; then
            die "$(basename "$program") contains '$needle'"
        fi
    done
    nonsys="$(otool -L "$program" | tail -n +2 | awk '$1 !~ "^/usr/lib/" && $1 !~ "^/System/" {print $1}')"
    [ -z "$nonsys" ] || die "$(basename "$program") links non-system libraries: $nonsys"
    echo "  ok: $(basename "$program")"
done

step "5. run a copy, in a folder of its own, with a scrubbed environment"
minos="$(otool -l "$APP/Contents/MacOS/avgen" | awk '/LC_BUILD_VERSION/{f=1} f && $1=="minos"{print $2; exit}')"
[ "$minos" = 26.0 ] || die "avgen needs macOS $minos; the package and the installer say 26.0"
plutil -lint "$APP/Contents/Info.plist" >/dev/null || die "Info.plist does not parse"
cp -R "$APP" "$SCRATCH/"
mkdir -p "$SCRATCH/home"
BIN="$SCRATCH/AV Gen.app/Contents/MacOS/avgen"
probe() { (cd / && env -i HOME="$SCRATCH/home" PATH=/usr/bin:/bin "$BIN" "$@"); }
probe --version || die "--version failed"
probe --describe version | cmp - "$RES/VERSION.json" || die "--describe version differs from VERSION.json"
probe --check-install || die "the app does not find its own files (--check-install)"
cat "$RES/VERSION.json"

step "6. hand-off"
mkdir -p "$OUT/handoff"
# The commit's date in UTC: compact in the archive's name, plain text in preview.json.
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
