#!/bin/bash
# Is this package signed with a Developer ID Installer certificate of that team, and notarized, with the ticket stapled?
#
#   tools/ci/check-pkg.sh <file.pkg> <team-id>
set -euo pipefail
pkg="${1:?usage: check-pkg.sh <file.pkg> <team-id>}"
team="${2:?usage: check-pkg.sh <file.pkg> <team-id>}"
die() { echo "check-pkg: FAIL: $*" >&2; exit 1; }
signature="$(pkgutil --check-signature "$pkg" 2>&1)" || die "not signed: $signature"
grep -F 'Status: signed by a developer certificate issued by Apple for distribution' <<< "$signature" >/dev/null \
    || die "not signed for distribution: $signature"
grep -E "^ *1\. Developer ID Installer: .*\($team\)\$" <<< "$signature" >/dev/null || die "not signed by team $team: $signature"
xcrun stapler validate "$pkg" >/dev/null || die "no stapled ticket"
assessment="$(spctl -a -vv -t install "$pkg" 2>&1)" || die "Gatekeeper refuses it: $assessment"
grep -F 'source=Notarized Developer ID' <<< "$assessment" >/dev/null || die "not notarized: $assessment"
echo "check-pkg: ok: $(basename "$pkg")"
