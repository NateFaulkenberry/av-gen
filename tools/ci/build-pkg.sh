#!/bin/bash
# Puts a finished AV Gen.app into the double-click installer. Not signed here: tools/ci/sign-pkg.sh does that.
#
#   tools/ci/build-pkg.sh <AV Gen.app> <meta.json> <out.pkg>      meta.json: from tools/package_app.sh's handoff/
#
# Small packages in one: the app; and some without files, whose script hands over to the logged-in person's own session
# (tools/ci/pkg/postinstall). Gemini is offered when OFFER_GEMINI in the app's install.sh is 1. Changes nothing on this machine.
set -euo pipefail
APP="${1:?usage: build-pkg.sh <AV Gen.app> <meta.json> <out.pkg>}"
META="${2:?usage: build-pkg.sh <AV Gen.app> <meta.json> <out.pkg>}"
OUT="${3:?usage: build-pkg.sh <AV Gen.app> <meta.json> <out.pkg>}"
HERE="$(cd "$(dirname "$0")" && pwd -P)"
ROOT="$(cd "$HERE/../.." && pwd -P)"
ID=com.avgen.installer
die() { echo "build-pkg: FAIL: $*" >&2; exit 1; }
field() { python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))[sys.argv[2]])' "$META" "$1"; }
version="$(field version)"; version="${version%%+*}" commit="$(field commit)" date="$(field date)" min="$(field minMacOS)"
[[ "$version" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ && "$commit" =~ ^[0-9a-f]{40}$ && "$min" =~ ^[0-9.]+$ && "$date" =~ ^[0-9A-Za-z\ ]+$ ]] || die "unexpected meta.json"
codesign --verify --deep --strict "$APP" || die "the app is not signed (ad-hoc is enough for a rehearsal)"
grep -q '^from_package()' "$APP/Contents/Resources/install.sh" || die "the app carries no install.sh that knows this package"
build="$(plutil -extract CFBundleVersion raw -o - "$APP/Contents/Info.plist")"
[ "$build" = "$version" ] || die "CFBundleVersion is '$build', not the version $version (tools/package_app.sh): an older package could replace a newer app"
gemini="$(sed -n 's/^OFFER_GEMINI=\([01]\) .*/\1/p' "$APP/Contents/Resources/install.sh")"
[[ "$gemini" =~ ^[01]$ ]] || die "no OFFER_GEMINI in the app's install.sh"

W="$(mktemp -d "${RUNNER_TEMP:-${TMPDIR:-/tmp}}/avgen-pkg.XXXXXX")"
trap 'rm -rf "${W:?}"' EXIT
fill() { # template -> result, with this build's facts
    python3 - "$1" "$2" "$ROOT/LICENSE" "$version" "$commit" "$date" "$min" "$build" "$gemini" "$HERE/pkg" <<'PY'
import sys
source, out, licence, version, commit, date, minimum, build, gemini, pkg = sys.argv[1:]
text = open(source, encoding="utf-8").read()
mark = "<!--gemini-->"
text = "".join(line for line in text.splitlines(True) if gemini == "1" or not line.rstrip().endswith(mark)).replace(mark, "")
sys.path.insert(0, pkg)
sys.dont_write_bytecode = True
from licence_page import licence_page
paragraphs = licence_page(open(licence, encoding="utf-8").read())
for name, value in (("VERSION", version), ("COMMIT", commit[:9]), ("DATE", date), ("MIN_MACOS", minimum),
                    ("MIN_MAJOR", minimum.split(".")[0]), ("LICENSE", paragraphs),
                    ("BUILD", build), ("GEMINI", "true" if gemini == "1" else "false")):
    text = text.replace("@%s@" % name, value)
open(out, "w", encoding="utf-8").write(text)
PY
}

mkdir -p "$W/root" "$W/parts" "$W/resources" "$W/s-app"
ditto "$APP" "$W/root/AV Gen.app"
# root:admin and group-writable, as macOS's own Applications folder is: an administrator can update it without a
# password (avgen update), and nobody else can change it. pkg/postinstall then gives it to the administrator who installs it.
chmod -R u+rwX,g+rwX,o+rX,o-w "$W/root/AV Gen.app"
pkgbuild --analyze --root "$W/root" "$W/parts.plist" >/dev/null
# Always this place, and always replaced, whatever the version there says.
/usr/libexec/PlistBuddy -c "Add :0:BundleIsRelocatable bool false" "$W/parts.plist" 2>/dev/null \
    || /usr/libexec/PlistBuddy -c "Set :0:BundleIsRelocatable false" "$W/parts.plist"
/usr/libexec/PlistBuddy -c "Set :0:BundleIsVersionChecked false" "$W/parts.plist"
install -m 755 "$HERE/pkg/preinstall" "$W/s-app/preinstall"
pkgbuild --root "$W/root" --component-plist "$W/parts.plist" --identifier $ID.app --version "$version" \
    --install-location /Applications --min-os-version "$min" --ownership recommended --scripts "$W/s-app" "$W/app-wheel.pkg" >/dev/null
# pkgbuild knows root:wheel only. The owner stands in two places: the list of files, and the archive Installer unpacks.
pkgutil --expand "$W/app-wheel.pkg" "$W/x"
lsbom "$W/x/Bom" | awk -F'\t' 'BEGIN{OFS="\t"} $1!="."{$3="0/80"} {print}' > "$W/bom.txt"
mkbom -i "$W/bom.txt" "$W/x/Bom"
(cd "$W/root" && find . | LC_ALL=C sort | cpio -o --quiet --format odc -R 0:80) | gzip -9 > "$W/x/Payload"
pkgutil --flatten "$W/x" "$W/parts/app.pkg"
steps=(app:here everything:everything add:add blackhole:blackhole claude:claude)
[ "$gemini" = 0 ] || steps+=(gemini:gemini both:both)
for step in "${steps[@]}"; do
    mkdir "$W/s"
    sed "s/@WHAT@/${step%%:*}/" "$HERE/pkg/postinstall" > "$W/s/postinstall"
    chmod 755 "$W/s/postinstall"
    ! grep -n '@[A-Z_]*@' "$W/s/postinstall" || die "a name was not filled in"
    pkgbuild --nopayload --identifier $ID.${step##*:} --version "$version" --scripts "$W/s" "$W/parts/${step##*:}.pkg" >/dev/null
    rm -rf "$W/s"
done
fill "$HERE/pkg/distribution.xml" "$W/distribution.xml"
for page in welcome terms conclusion; do fill "$HERE/pkg/resources/$page.html" "$W/resources/$page.html"; done
! grep -rEn '@[A-Z_]+@' "$W/distribution.xml" "$W/resources" || die "a name was not filled in"
xmllint --noout "$W/distribution.xml"
productbuild --distribution "$W/distribution.xml" --resources "$W/resources" --package-path "$W/parts" "$W/out.pkg" >/dev/null

# What is in it is what went in.
pkgutil --expand-full "$W/out.pkg" "$W/check"
codesign --verify --deep --strict "$W/check/app.pkg/Payload/AV Gen.app" || die "the app's signature does not survive the package"
diff -r --no-dereference "$APP" "$W/check/app.pkg/Payload/AV Gen.app" >/dev/null || die "the app in the package is not the app given"
mkdir -p "$(dirname "$OUT")"
mv -f "$W/out.pkg" "$OUT"
echo "build-pkg: $OUT (not signed), version $version, commit ${commit:0:9}"
