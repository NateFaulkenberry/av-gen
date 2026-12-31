#!/bin/bash
# Is this feed signed with that key, and does it offer exactly the archive latest.json names, signed with it too?
#
#   tools/ci/check-feed.sh <appcast.xml> <latest.json> <archive.zip> <public-key-file>
set -euo pipefail
feed="${1:?usage: check-feed.sh <appcast.xml> <latest.json> <archive.zip> <public-key-file>}"
manifest="${2:?}" archive="${3:?}" key_file="${4:?}"
HERE="$(cd "$(dirname "$0")" && pwd -P)"
die() { echo "check-feed: FAIL: $*" >&2; exit 1; }
[ -s "$key_file" ] || die "no public key"
key="$(tr -d '[:space:]' < "$key_file")"
swift "$HERE/ed25519.swift" check-feed "$key" "$feed" || die "the feed's signature does not verify"
signature="$(python3 -I - "$feed" "$manifest" "$archive" <<'PY'
import json, os, sys
import xml.etree.ElementTree as ET
feed, manifest, archive = sys.argv[1:]
def die(why): sys.exit("check-feed: FAIL: " + why)
if b"<!DOCTYPE" in open(feed, "rb").read(): die("a document type")
s = "{http://www.andymatuschak.org/xml-namespaces/sparkle}"
m = json.load(open(manifest))
channel = ET.parse(feed).getroot().find("channel")
items = channel.findall("item")
if len(items) != 1: die("%d versions, not one" % len(items))
if channel.findtext(s + "bundleIdentifier") != "com.avgen.avgen": die("not AV Gen's bundle identifier")
item, version = items[0], m["version"].split("+")[0]
for name, want in (("version", m["build"]), ("shortVersionString", version), ("minimumSystemVersion", m["minMacOS"]), ("hardwareRequirements", "arm64")):
    if item.findtext(s + name) != want: die("%s is %r, not %r" % (name, item.findtext(s + name), want))
e = item.find("enclosure")
if not e.get("url").endswith("/releases/download/v%s/%s" % (version, m["file"])): die("it offers " + e.get("url"))
if not int(e.get("length")) == m["size"] == os.path.getsize(archive): die("the archive's size differs")
json.loads(item.findtext("description"))["entries"]
print(e.get(s + "edSignature"))
PY
)" || exit 1
swift "$HERE/ed25519.swift" check "$key" "$archive" "$signature" || die "the archive's signature does not verify"
echo "check-feed: ok"
