#!/bin/bash
# Writes and signs the feed AV Gen reads to find a newer version: appcast.xml, beside the archive tools/ci/sign-app.sh made.
#
#   tools/ci/sign-feed.sh <signed-dir>      needs GITHUB_REPOSITORY=owner/name
#
# The private key comes in SPARKLE_ED_KEY and goes to Sparkle's sign_update through standard input, never on a command line.
# Then feed and archive are checked with the public key in the repository (resources/update-public-key.txt), so a wrong key fails
# here and not on people's Macs. Without either half there is no feed, which is said; then only a preview can be published.
# AVGEN_SIGN_IDENTITY=-   a rehearsal: a key made for this run and thrown away, never a published feed.
#
# Nothing here prints a secret, and this script must stay free of `set -x`.
set -euo pipefail
OUT="${1:?usage: sign-feed.sh <signed-dir>}"
HERE="$(cd "$(dirname "$0")" && pwd -P)"
ROOT="$(cd "$HERE/../.." && pwd -P)"
REPO="${GITHUB_REPOSITORY:?set GITHUB_REPOSITORY=owner/name}"
die() { echo "sign-feed: FAIL: $*" >&2; exit 1; }
[ -s "$OUT/latest.json" ] || die "no latest.json in $OUT (sign-app.sh runs first)"
field() { python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))[sys.argv[2]])' "$OUT/latest.json" "$1"; }

WORK="$(mktemp -d "${RUNNER_TEMP:-${TMPDIR:-/tmp}}/avgen-sign-feed.XXXXXX")"
[ -d "$WORK" ] || die "no work folder"
trap 'rm -rf "${WORK:?}"' EXIT

PUBLIC="${AVGEN_UPDATE_PUBLIC_KEY:-$ROOT/resources/update-public-key.txt}"
KEY="${SPARKLE_ED_KEY:-}"
unset SPARKLE_ED_KEY # from here on only sign_update is given it
if [ "${AVGEN_SIGN_IDENTITY:-}" = - ]; then
    PUBLIC="$WORK/public"
    swift "$HERE/ed25519.swift" new "$WORK/private" > "$PUBLIC"
    KEY="$(cat "$WORK/private")"
    rm -f "${WORK:?}/private"
elif [ -z "$KEY" ] || [ ! -s "$PUBLIC" ]; then
    echo "::warning title=NO UPDATE FEED::the update key is not set up (SPARKLE_ED_KEY, resources/update-public-key.txt); this build can only be published as a preview"
    exit 0
fi

# Sparkle's own signing tool, from the release the app carries.
TOOLS="${AVGEN_SPARKLE_DIR:-}"
if [ -z "$TOOLS" ]; then
    version="$(sed -n 's/^set(AVGEN_SPARKLE_VERSION "\(.*\)")$/\1/p' "$ROOT/cmake/Sparkle.cmake")"
    pin="$(sed -n 's/^set(AVGEN_SPARKLE_SHA256 "\(.*\)")$/\1/p' "$ROOT/cmake/Sparkle.cmake")"
    curl -fsSL --retry 5 --retry-delay 5 --retry-all-errors -o "$WORK/sparkle.tar.xz" \
        "https://github.com/sparkle-project/Sparkle/releases/download/$version/Sparkle-$version.tar.xz"
    [ -n "$pin" ] && [ "$(shasum -a 256 "$WORK/sparkle.tar.xz" | awk '{print $1}')" = "$pin" ] || die "Sparkle $version does not have the pinned checksum"
    TOOLS="$WORK/sparkle"
    mkdir "$TOOLS"
    tar -xJf "$WORK/sparkle.tar.xz" -C "$TOOLS" ./bin/sign_update 2>/dev/null || tar -xJf "$WORK/sparkle.tar.xz" -C "$TOOLS" bin/sign_update
fi
sign() { printf '%s\n' "$KEY" | "$TOOLS/bin/sign_update" --ed-key-file - -p "$1"; }

archive="$OUT/$(field file)"
[ "$(shasum -a 256 "$archive" | awk '{print $1}')" = "$(field sha256)" ] || die "the archive is not the one latest.json names"
signature="$(sign "$archive")" || die "the archive could not be signed" # its message could quote the key, so it is not repeated
[[ "$signature" =~ ^[A-Za-z0-9+/]{86}==$ ]] || die "sign_update gave no signature"
unzip -p "$archive" 'AV Gen.app/Contents/Resources/whats-new.json' > "$WORK/whats-new.json" || die "the app has no whats-new.json"

# One version, its own. What's New travels as the app's own list, so a person who skipped ten versions sees all ten.
python3 - "$OUT/latest.json" "$WORK/whats-new.json" "$REPO" "$signature" "$WORK/appcast.xml" <<'PY'
import email.utils, json, sys
from xml.sax.saxutils import escape, quoteattr
manifest, news, repo, signature, out = sys.argv[1:]
m = json.load(open(manifest))
version = m["version"].split("+")[0]
url = "https://github.com/%s/releases/download/v%s/%s" % (repo, version, m["file"])
json.load(open(news))
with open(out, "w", encoding="utf-8") as f:
    f.write('<?xml version="1.0" encoding="utf-8"?>\n'
            '<rss version="2.0" xmlns:sparkle="http://www.andymatuschak.org/xml-namespaces/sparkle">\n<channel>\n<title>AV Gen</title>\n'
            "<sparkle:bundleIdentifier>com.avgen.avgen</sparkle:bundleIdentifier>\n<item>\n")
    f.write("<title>%s</title>\n<pubDate>%s</pubDate>\n" % (escape(version), email.utils.formatdate()))
    f.write("<sparkle:version>%s</sparkle:version>\n<sparkle:shortVersionString>%s</sparkle:shortVersionString>\n" % (escape(m["build"]), escape(version)))
    f.write("<sparkle:minimumSystemVersion>%s</sparkle:minimumSystemVersion>\n" % escape(m["minMacOS"]))
    f.write("<sparkle:hardwareRequirements>arm64</sparkle:hardwareRequirements>\n")
    f.write('<description sparkle:format="plain-text">%s</description>\n' % escape(open(news, encoding="utf-8").read()))
    f.write('<enclosure url=%s length="%d" type="application/octet-stream" sparkle:edSignature=%s/>\n</item>\n</channel>\n</rss>\n'
            % (quoteattr(url), m["size"], quoteattr(signature)))
PY
sign "$WORK/appcast.xml" > /dev/null || die "the feed could not be signed"
KEY=""
"$HERE/check-feed.sh" "$WORK/appcast.xml" "$OUT/latest.json" "$archive" "$PUBLIC"
mv -f "$WORK/appcast.xml" "$OUT/appcast.xml"
echo "sign-feed: $([ "${AVGEN_SIGN_IDENTITY:-}" = - ] && echo 'signed with a throwaway key (not publishable)' || echo 'signed'): $OUT/appcast.xml"
