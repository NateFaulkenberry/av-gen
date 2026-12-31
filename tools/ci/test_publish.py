#!/usr/bin/env python3
"""What tools/ci/publish.sh and publish-preview.sh publish, with a stand-in for GitHub (gh) and for Apple's checks.

    python3 tools/ci/test_publish.py

Nothing is uploaded, signed or fetched. An unsigned installer package must never get through."""
import hashlib, json, os, subprocess, tempfile, unittest, zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
OLD, NEW, TEAM = "a" * 40, "b" * 40, "TEAM123456"
GH = r'''#!/usr/bin/env python3
"""GitHub, as far as publish.sh sees it: releases in $FAKE/releases.json, every change in $FAKE/calls."""
import hashlib, json, os, sys
fake, a = os.environ["FAKE"], sys.argv[1:]
path = fake + "/releases.json"
db = json.load(open(path)) if os.path.exists(path) else []
have = lambda name: os.path.exists(fake + "/" + name)
opt = lambda name: a[a.index(name) + 1] if name in a else None
def done(): json.dump(db, open(path, "w")); sys.exit(0)
def log(): open(fake + "/calls", "a").write(" ".join(a) + "\n")
def find(tag): return next((r for r in db if r["tag"] == tag), None) or sys.exit("release not found")
if a[0] == "api":
    url = next(x for x in a[1:] if x.startswith("repos/"))
    if "DELETE" in a:
        log(); db[:] = [r for r in db if str(r["id"]) != url.split("/")[-1]]; done()
    if "/releases" in url:
        if have("no-network"): sys.exit("could not connect")
        for r in db: print(r["id"], r["tag"], json.dumps(r["draft"]), r["commit"], sep="\t")
    elif url.endswith("...main"): print(open(fake + "/later-workflows").read() if have("later-workflows") else 0)
    else: print(open(fake + "/relation").read() if have("relation") else "diverged")
elif a[1] == "create":
    log()
    if have("refuse-create"): sys.exit("HTTP 403: Resource not accessible by integration")
    files = [x for x in a[3:] if os.path.isfile(x) and x != opt("--notes-file")]
    db.append(dict(id=len(db) + 100, tag=a[2], draft="--draft" in a, commit=opt("--target"), latest=False, notes=open(opt("--notes-file")).read(),
                   files={os.path.basename(x): "sha256:" + ("0" * 64 if have("damage") else hashlib.sha256(open(x, "rb").read()).hexdigest()) for x in files}))
    done()
elif a[1] == "view":
    for name, digest in find(a[2])["files"].items(): print(name, digest, sep="\t") if "digest" in opt("--jq") else print(name)
elif a[1] == "edit":
    log()
    if have("refuse-edit"): sys.exit("HTTP 403: Resource not accessible by integration")
    r = find(a[2]); r["draft"] = "--draft=false" not in a
    for other in db: other["latest"] = other is r and "--latest" in a
    done()
elif a[1] == "delete-asset":
    log(); del find(a[2])["files"][a[3]]; done()
else: sys.exit("not expected: " + " ".join(a))
'''
# The same for publish-preview.sh, whose release is replaced in place; $FAKE/preview.json is what it holds.
GH_PREVIEW = r'''#!/bin/bash
echo "$*" >> "$FAKE/calls"
case "$1 $2" in
"release view") [ -f "$FAKE/preview.json" ] || { echo "release not found" >&2; exit 1; }
    echo '{"assets":[{"name":"preview.json"},{"name":"AV-Gen-Installer.pkg"}]}' ;;
"release download") while [ $# -gt 0 ]; do [ "$1" = --dir ] && cp "$FAKE/preview.json" "$2/"; shift; done ;;
"release upload") [ "$(basename "$4")" != preview.json ] || cp "$4" "$FAKE/uploaded.json" ;;
"api repos/"*) [ ! -f "$FAKE/relation" ] && echo behind || cat "$FAKE/relation" ;;
"release create" | "release edit") while [ $# -gt 0 ]; do [ "$1" = --notes-file ] && cp "$2" "$FAKE/notes.md"; shift; done ;;
esac
'''
# What macOS says of a package signed by TEAM and notarized, unless FAKE/unsigned or FAKE/no-ticket is there.
PKGUTIL = r'''#!/bin/bash
[ -f "$FAKE/unsigned" ] && { echo '   Status: no signature'; exit 1; }
printf 'Package "x":\n   Status: signed by a developer certificate issued by Apple for distribution\n   Certificate Chain:\n    1. Developer ID Installer: Somebody (TEAM123456)\n'
'''
# check-feed.sh has checks of its own (test_feed.py); here only whether publishing waits for them.
SWIFT = '#!/bin/bash\n[ ! -f "$FAKE/bad-feed" ]\n'
FEED = """<rss xmlns:sparkle="http://www.andymatuschak.org/xml-namespaces/sparkle"><channel><sparkle:bundleIdentifier>com.avgen.avgen</sparkle:bundleIdentifier>
<item><sparkle:version>{build}</sparkle:version><sparkle:shortVersionString>{version}</sparkle:shortVersionString><sparkle:minimumSystemVersion>26.0</sparkle:minimumSystemVersion>
<sparkle:hardwareRequirements>arm64</sparkle:hardwareRequirements><description>{{"entries": []}}</description>
<enclosure url="https://github.com/o/r/releases/download/v{version}/{file}" length="{size}" sparkle:edSignature="x"/></item></channel></rss>"""
XCRUN = '#!/bin/bash\n[ ! -f "$FAKE/no-ticket" ]\n'
SPCTL = '#!/bin/bash\necho "x: accepted\nsource=Notarized Developer ID" >&2\n'


class Bench(unittest.TestCase):
    GH = GH

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.dir, self.fake, tools = (os.path.join(self.tmp.name, n) for n in ("package", "fake", "bin"))
        for d in (self.dir, self.fake, tools):
            os.mkdir(d)
        for name, body in (("gh", self.GH), ("pkgutil", PKGUTIL), ("xcrun", XCRUN), ("spctl", SPCTL), ("swift", SWIFT)):
            with open(os.path.join(tools, name), "w") as f:
                f.write(body)
            os.chmod(os.path.join(tools, name), 0o755)
        self.env = dict(os.environ, PATH=tools + ":" + os.environ["PATH"], FAKE=self.fake, GITHUB_REPOSITORY="o/r", AVGEN_UPDATE_PUBLIC_KEY=os.path.join(self.fake, "key"))
        self.mark("key", "public")

    def package(self, pkg=True, **changes):
        name = "AV-Gen-20260101-bbbbbbbbb-arm64.zip"
        path = os.path.join(self.dir, name)
        with zipfile.ZipFile(path, "w") as z:
            z.writestr("AV Gen.app/Contents/Resources/install.sh", "x")
            z.writestr("AV Gen.app/Contents/Resources/whats-new.json", json.dumps({"version": "0.3.142", "entries": [
                {"version": "0.3.142", "date": "2026-01-01", "text": "Grass bends."}, {"version": "0.3.120", "date": "2025-12-30", "text": "Older."}]}))
        self.manifest = dict(version="0.3.142", commit=NEW, date="1 Jan 2026", file=name, size=os.path.getsize(path),
                             sha256=self.sha(path), minMacOS="26.0", teamId=TEAM, build="0.3.142")
        if pkg:
            path = os.path.join(self.dir, "AV-Gen-Installer.pkg")
            with open(path, "w") as f:
                f.write("a package")
            self.manifest.update(pkgFile="AV-Gen-Installer.pkg", pkgSize=os.path.getsize(path), pkgSha256=self.sha(path), pkgTeamId=TEAM)
        self.manifest.update(changes)
        with open(os.path.join(self.dir, "latest.json"), "w") as f:
            json.dump(self.manifest, f)
        with open(os.path.join(self.dir, "appcast.xml"), "w") as f:
            f.write(FEED.format(**dict(self.manifest, version=self.manifest["version"].split("+")[0])))

    @staticmethod
    def sha(path):
        with open(path, "rb") as f:
            return hashlib.sha256(f.read()).hexdigest()

    def mark(self, name, text=""):
        with open(os.path.join(self.fake, name), "w") as f:
            f.write(text)


class Publish(Bench):
    def releases(self, *versions, **fields):
        """What is published already, oldest first; the last one is Latest."""
        self.mark("releases.json", json.dumps([dict(dict(id=i, tag="v" + v, draft=False, commit=OLD, latest=v == versions[-1], notes="",
                                                         files={"a.zip": "", "latest.json": ""}), **fields) for i, v in enumerate(versions)]))

    def now(self):
        path = os.path.join(self.fake, "releases.json")
        if not os.path.exists(path):
            return []
        with open(path) as f:
            return json.load(f)

    def run_it(self, *args):
        out = os.path.join(self.fake, "output")
        r = subprocess.run([os.path.join(HERE, "publish.sh"), *args, self.dir], env=dict(self.env, GITHUB_OUTPUT=out), text=True,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.said = os.path.exists(out)
        calls = os.path.join(self.fake, "calls")
        lines = []
        if os.path.exists(calls):
            with open(calls) as f:
                lines = f.read().splitlines()
            os.remove(calls)
        return r.returncode, r.stdout, lines

    def refused(self, why):
        rc, text, changes = self.run_it()
        self.assertNotEqual(rc, 0, text)
        self.assertIn(why, text)
        self.assertEqual((changes, self.said), ([], False))

    def test_a_draft_first_then_public_and_latest_in_one_step(self):
        self.releases("0.3.130")
        self.package()
        rc, text, changes = self.run_it()
        self.assertEqual(rc, 0, text)
        self.assertTrue(self.said)
        self.assertEqual([c.split()[1] for c in changes], ["create", "edit"])
        self.assertIn("--draft ", changes[0])
        self.assertIn("--target " + NEW, changes[0])
        self.assertIn("--draft=false --prerelease=false --latest", changes[1])
        old, new = self.now()
        self.assertEqual((new["tag"], new["draft"], new["latest"], old["latest"]), ("v0.3.142", False, True, False))
        self.assertEqual(sorted(new["files"]), sorted([self.manifest["file"], "AV-Gen-Installer.pkg", "appcast.xml", "latest.json"]))
        self.assertTrue(new["notes"].startswith("- Grass bends.\n\n"), new["notes"])  # not what 0.3.130 had already
        self.assertIn("download AV-Gen-Installer.pkg, double-click it", new["notes"])
        self.assertIn(self.manifest["pkgSha256"], new["notes"])

    def test_the_first_one(self):
        self.package()
        self.assertEqual(self.run_it()[0], 0)
        self.assertIn("- Older.", self.now()[0]["notes"])

    def test_a_rehearsal_changes_nothing(self):
        self.releases("0.3.130")
        self.package(version="0.3.142+local", teamId="", pkgTeamId="")
        rc, text, changes = self.run_it("--dry-run")
        self.assertEqual((rc, changes, self.said), (0, [], False), text)
        self.assertEqual(text.count("publishing for real would fail"), 3)

    def test_without_the_certificate_the_app_goes_alone(self):
        self.package(pkg=False)
        rc, text, _ = self.run_it()
        self.assertEqual(rc, 0, text)
        self.assertIn("No double-click installer", text)
        self.assertEqual(len(self.now()[0]["files"]), 3)

    def test_what_is_not_a_publishable_package(self):
        self.package(pkgTeamId="")
        self.refused("not signed with a Developer ID Installer")
        self.package(teamId="")
        self.refused("is not signed with a Developer ID")
        self.package(teamId="OTHER12345", pkgTeamId="OTHER12345")
        self.refused("not signed by team OTHER12345")
        self.package(pkgSha256="0" * 64)
        self.refused("pkgSha256")
        self.package(sha256="0" * 64)
        self.refused("does not match the manifest's sha256")
        self.package(build="0.3.141")
        self.refused("build number")

    def test_no_feed_no_release(self):
        self.package()
        self.mark("bad-feed")
        self.refused("the update feed did not pass its check")
        os.remove(os.path.join(self.fake, "bad-feed"))
        self.mark("key")
        self.refused("no public key")
        self.mark("key", "public")
        os.remove(os.path.join(self.dir, "appcast.xml"))
        self.refused("there is no signed update feed")

    def test_an_unsigned_package_whose_manifest_says_it_is_signed(self):
        self.package()
        self.mark("unsigned")
        self.refused("not signed")

    def test_no_ticket(self):
        self.package()
        self.mark("no-ticket")
        self.refused("no stapled ticket")

    def test_a_package_the_manifest_does_not_name(self):
        self.package(pkg=False)
        with open(os.path.join(self.dir, "AV-Gen-Installer.pkg"), "w") as f:
            f.write("x")
        self.refused("does not name")

    def test_a_number_that_is_not_a_published_one(self):
        for version in ("0.3.142+local", "0.3.0+shallow", "0.3.0+nogit"):
            self.package(version=version)
            self.refused("is not a published kind")

    def test_the_number_must_be_higher_than_every_one_so_far(self):
        self.package()
        for was in ("0.3.142", "0.3.143", "0.3.1000", "0.4.1", "1.0.0"):
            self.releases(was, "0.3.99")  # 0.3.99 is Latest: the higher one was withdrawn
            self.refused("not higher")
            self.assertEqual(self.run_it("--dry-run")[::2], (0, []))  # a branch's rehearsal goes on
        for was in ("0.3.141", "0.3.99", "0.2.900"):
            self.releases(was)
            self.assertEqual(self.run_it()[0], 0, was)

    def test_an_old_run_that_ends_late(self):
        self.releases("0.3.150")
        self.mark("relation", "ahead")
        self.package()
        rc, text, changes = self.run_it()
        self.assertEqual((rc, changes, self.said), (0, [], False), text)
        self.assertIn("nothing to do", text)

    def test_the_same_commit_twice(self):
        self.releases("0.3.142", commit=NEW)
        self.package()
        self.assertEqual(self.run_it()[::2], (0, []))

    def test_a_draft_left_by_a_stopped_run_is_replaced(self):
        self.releases("0.3.142", draft=True)
        self.package()
        self.assertEqual(self.run_it()[0], 0)
        self.assertEqual([(r["tag"], r["draft"], r["commit"]) for r in self.now()], [("v0.3.142", False, NEW)])

    def test_a_file_that_arrives_damaged(self):
        self.releases("0.3.130")
        self.package()
        self.mark("damage")
        rc, text, _ = self.run_it()
        self.assertEqual((rc, self.said), (1, False), text)
        self.assertEqual([(r["tag"], r["latest"]) for r in self.now()], [("v0.3.130", True)])

    def test_a_tag_github_refuses_because_of_a_later_push(self):
        self.releases("0.3.130")
        self.package()
        for step in ("refuse-create", "refuse-edit"):
            self.mark(step)
            self.assertNotEqual(self.run_it()[0], 0)  # refused for another reason
            self.mark("later-workflows", "1")
            rc, text, _ = self.run_it()
            self.assertEqual((rc, self.said), (0, False), text)
            self.assertIn("::warning title=Not published::", text)
            self.assertEqual([(r["tag"], r["latest"]) for r in self.now()], [("v0.3.130", True)])
            os.remove(os.path.join(self.fake, step))
            os.remove(os.path.join(self.fake, "later-workflows"))

    def test_when_the_releases_cannot_be_read(self):
        self.package()
        self.mark("no-network")
        self.refused("cannot read the releases")

    def test_the_newest_ten_keep_their_files(self):
        self.releases(*["0.3.%d" % n for n in range(95, 107)])
        self.package()
        self.assertEqual(self.run_it()[0], 0)
        self.assertEqual([r["tag"] for r in self.now() if not r["files"]], ["v0.3.95", "v0.3.96", "v0.3.97"])


class Preview(Bench):
    GH = GH_PREVIEW

    def run_it(self, *args):
        r = subprocess.run([os.path.join(HERE, "publish-preview.sh"), *args, self.dir], env=self.env, text=True,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        with open(os.path.join(self.fake, "calls"), "a+") as f:
            f.seek(0)
            lines = f.read().splitlines()
            f.truncate(0)
        return r.returncode, r.stdout, [line for line in lines if line.split()[1] in ("upload", "create", "edit") or "PATCH" in line]

    def refused(self, why):
        rc, text, changes = self.run_it()
        self.assertNotEqual(rc, 0, text)
        self.assertIn(why, text)
        self.assertEqual(changes, [])

    def test_app_then_package_then_the_manifest_under_its_old_name(self):
        self.package()
        os.remove(os.path.join(self.dir, "appcast.xml"))  # a preview needs no update key
        self.mark("preview.json", json.dumps({"commit": OLD, "build": "0.3.77"}))
        rc, text, changes = self.run_it()
        self.assertEqual(rc, 0, text)
        self.assertEqual([os.path.basename(c.split()[3]) for c in changes if " upload " in c], [self.manifest["file"], "AV-Gen-Installer.pkg", "preview.json"])
        self.assertIn("--prerelease --latest=false", changes[3])
        with open(os.path.join(self.fake, "uploaded.json")) as f:
            self.assertEqual(json.load(f), self.manifest)
        with open(os.path.join(self.fake, "notes.md")) as f:
            self.assertIn("AV-Gen-Installer.pkg (version 0.3.142, commit bbbbbbbbb): " + self.manifest["pkgSha256"], f.read())

    def test_what_is_not_published(self):
        self.package(teamId="")
        self.refused("is not signed with a Developer ID")
        self.package(version="0.3.142+local")
        self.refused("is not a published kind")
        self.assertEqual(self.run_it("--dry-run")[::2], (0, []))
        self.package()
        self.mark("unsigned")
        self.refused("not signed")

    def test_the_number_must_rise(self):
        self.package()
        for was, good in (("0.3.142", False), ("0.3.1000", False), ("1.0.0", False), ("0.3.141", True), ("0.2.900", True)):
            self.mark("preview.json", json.dumps({"commit": OLD, "build": was}))
            if good:
                self.assertEqual(self.run_it()[0], 0, was)
            else:
                self.refused("not higher")
        self.mark("relation", "ahead")
        self.assertEqual(self.run_it()[::2], (0, []))
        self.mark("preview.json", json.dumps({"commit": NEW, "build": "0.3.142"}))
        self.assertEqual(self.run_it()[::2], (0, []))


if __name__ == "__main__":
    unittest.main()
