#!/bin/bash
# Puts a finished AV Gen.app into the double-click installer. Not signed here: tools/ci/sign-pkg.sh does that.
#
#   tools/ci/build-pkg.sh <AV Gen.app> <meta.json> <out.pkg>      meta.json: from tools/package_app.sh's handoff/
#
# Three small packages in one: the app; and two without files, whose script asks the logged-in person's own session to go
# on with the guided installer or with BlackHole (tools/ci/pkg/). Changes nothing on this machine.
set -euo pipefail
APP="${1:?usage: build-pkg.sh <AV Gen.app> <meta.json> <out.pkg>}"
META="${2:?usage: build-pkg.sh <AV Gen.app> <meta.json> <out.pkg>}"
OUT="${3:?usage: build-pkg.sh <AV Gen.app> <meta.json> <out.pkg>}"
HERE="$(cd "$(dirname "$0")" && pwd -P)"
ROOT="$(cd "$HERE/../.." && pwd -P)"
ID=com.avgen.installer
die() { echo "build-pkg: FAIL: $*" >&2; exit 1; }
field() { python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))[sys.argv[2]])' "$META" "$1"; }
version="$(field version)" commit="$(field commit)" date="$(field date)" min="$(field minMacOS)"
[[ "$version" =~ ^[0-9.]+$ && "$commit" =~ ^[0-9a-f]{40}$ && "$min" =~ ^[0-9.]+$ && "$date" =~ ^[0-9A-Za-z\ ]+$ ]] || die "unexpected meta.json"
codesign --verify --deep --strict "$APP" || die "the app is not signed (ad-hoc is enough for a rehearsal)"
grep -q '^from_package()' "$APP/Contents/Resources/install.sh" || die "the app carries no install.sh that knows this package"

W="$(mktemp -d "${RUNNER_TEMP:-${TMPDIR:-/tmp}}/avgen-pkg.XXXXXX")"
trap 'rm -rf "${W:?}"' EXIT
fill() { # template -> result, with this build's facts
    python3 - "$1" "$2" "$ROOT/LICENSE" "$version" "$commit" "$date" "$min" <<'PY'
import html, sys
source, out, licence, version, commit, date, minimum = sys.argv[1:]
text = open(source).read()
paragraphs = "".join("<p>%s</p>\n" % html.escape(p.strip()) for p in open(licence).read().split("\n\n") if p.strip())
for name, value in (("VERSION", version), ("COMMIT", commit[:9]), ("DATE", date), ("MIN_MACOS", minimum),
                    ("MIN_MAJOR", minimum.split(".")[0]), ("LICENSE", paragraphs)):
    text = text.replace("@%s@" % name, value)
open(out, "w").write(text)
PY
}

mkdir -p "$W/root" "$W/parts" "$W/resources" "$W/s-app"
ditto "$APP" "$W/root/AV Gen.app"
# root:admin and group-writable, as macOS's own Applications folder is: an administrator can update it without a
# password (avgen update), and nobody else can change it.
chmod -R u+rwX,g+rwX,o+rX,o-w "$W/root/AV Gen.app"
pkgbuild --analyze --root "$W/root" "$W/parts.plist" >/dev/null
# Always this place, and always replaced, whatever the version there says.
/usr/libexec/PlistBuddy -c "Add :0:BundleIsRelocatable bool false" "$W/parts.plist" 2>/dev/null \
    || /usr/libexec/PlistBuddy -c "Set :0:BundleIsRelocatable false" "$W/parts.plist"
/usr/libexec/PlistBuddy -c "Set :0:BundleIsVersionChecked false" "$W/parts.plist"
install -m 755 "$HERE/pkg/preinstall" "$W/s-app/preinstall"
script() { mkdir -p "$W/s-$1"; sed "s/@WHAT@/$1/" "$HERE/pkg/postinstall" > "$W/s-$1/postinstall"; chmod 755 "$W/s-$1/postinstall"; }
script app; script everything; script blackhole
pkgbuild --root "$W/root" --component-plist "$W/parts.plist" --identifier $ID.app --version "$version" \
    --install-location /Applications --min-os-version "$min" --ownership recommended --scripts "$W/s-app" "$W/app-wheel.pkg" >/dev/null
# pkgbuild knows root:wheel only; the list of files inside the package is what says who owns them.
pkgutil --expand "$W/app-wheel.pkg" "$W/x"
lsbom "$W/x/Bom" | awk -F'\t' 'BEGIN{OFS="\t"} $1!="."{$3="0/80"} {print}' > "$W/bom.txt"
mkbom -i "$W/bom.txt" "$W/x/Bom"
pkgutil --flatten "$W/x" "$W/parts/app.pkg"
for what in everything blackhole; do
    pkgbuild --nopayload --identifier $ID.$what --version "$version" --scripts "$W/s-$what" "$W/parts/$what.pkg" >/dev/null
done
fill "$HERE/pkg/distribution.xml" "$W/distribution.xml"
for page in welcome terms conclusion; do fill "$HERE/pkg/resources/$page.html" "$W/resources/$page.html"; done
! grep -rEn '@[A-Z_]+@' "$W/distribution.xml" "$W/resources" "$W"/s-* || die "a name was not filled in"
xmllint --noout "$W/distribution.xml"
productbuild --distribution "$W/distribution.xml" --resources "$W/resources" --package-path "$W/parts" "$W/out.pkg" >/dev/null

# What is in it is what went in.
pkgutil --expand-full "$W/out.pkg" "$W/check"
codesign --verify --deep --strict "$W/check/app.pkg/Payload/AV Gen.app" || die "the app's signature does not survive the package"
diff -r "$APP" "$W/check/app.pkg/Payload/AV Gen.app" >/dev/null || die "the app in the package is not the app given"
mkdir -p "$(dirname "$OUT")"
mv -f "$W/out.pkg" "$OUT"
echo "build-pkg: $OUT (not signed), version $version, commit ${commit:0:9}"
