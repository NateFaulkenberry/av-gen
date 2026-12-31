# Sourced by publish.sh and publish-preview.sh: is what sign-app.sh and sign-pkg.sh made fit to be published?
#
# Needs dir (the package folder), dry (1: a rehearsal) and me (the script's name). Gives manifest, field, optional, file, commit,
# sha, size, date, build, pkg, die, refuse and change. Ends the script when something is wrong.
die() { echo "$me: $*" >&2; exit 1; }
change() { if [[ $dry == 1 ]]; then echo "dry run, not done: $*"; else "$@"; fi; }

manifest="$dir/latest.json"
[[ -s "$manifest" ]] || die "no $manifest"
field() { python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))[sys.argv[2]])' "$manifest" "$1"; }
file="$(field file)"; commit="$(field commit)"; sha="$(field sha256)"; size="$(field size)"; date="$(field date)"
[[ "$file" =~ ^AV-Gen-[0-9]{8}-[0-9a-f]{9}-arm64\.zip$ ]] || die "unexpected archive name '$file'"
[[ "$commit" =~ ^[0-9a-f]{40}$ ]] || die "unexpected commit '$commit'"
[[ -s "$dir/$file" ]] || die "no $dir/$file"
[[ "$(shasum -a 256 "$dir/$file" | awk '{print $1}')" == "$sha" ]] || die "$file does not match the manifest's sha256"
[[ "$(wc -c < "$dir/$file" | tr -d ' ')" == "$size" ]] || die "$file does not match the manifest's size"

# For real, only a signed, notarized build that carries its installer. (A dry run passes, and says what is missing.)
refuse() { [[ $dry == 1 ]] || die "$1"; echo "$me: note: $1; publishing for real would fail"; }
[[ "$(field version)" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]] || refuse "version $(field version) is not a published kind (cmake/GitRevision.cmake)"
[[ -n "$(field teamId)" ]] || refuse "$file is not signed with a Developer ID"
unzip -Z1 "$dir/$file" | grep -x 'AV Gen.app/Contents/Resources/install.sh' >/dev/null || refuse "$file has no install.sh"

# The double-click installer (tools/ci/sign-pkg.sh). Without its certificate there is none, and the app is published alone.
optional() { python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get(sys.argv[2], ""))' "$manifest" "$1"; }
build="$(optional build)"
pkg="$(optional pkgFile)"
PKG=AV-Gen-Installer.pkg
others="$(find "$dir" -name '*.pkg' ! -name "${pkg:-none}")"
[[ -z "$others" ]] || die "a package latest.json does not name: $others"
if [[ -n "$pkg" ]]; then
    [[ "$pkg" == "$PKG" ]] || die "unexpected package name '$pkg'"
    [[ -s "$dir/$pkg" ]] || die "no $dir/$pkg"
    [[ "$(shasum -a 256 "$dir/$pkg" | awk '{print $1}')" == "$(field pkgSha256)" ]] || die "$pkg does not match the manifest's pkgSha256"
    [[ "$(wc -c < "$dir/$pkg" | tr -d ' ')" == "$(field pkgSize)" ]] || die "$pkg does not match the manifest's pkgSize"
    # The file itself is asked, not only the manifest: an unsigned package is never published.
    team="$(field teamId)"
    if [[ -z "$team" || "$(field pkgTeamId)" != "$team" ]]; then refuse "$pkg is not signed with a Developer ID Installer certificate"
    else "$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)/check-pkg.sh" "$dir/$pkg" "$team" || refuse "$pkg did not pass its check"; fi
else
    echo "::warning title=No double-click installer::this build has no $PKG (its certificate is not set up); the app is published without it"
fi
