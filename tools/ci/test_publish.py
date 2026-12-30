#!/usr/bin/env python3
"""What tools/ci/publish-preview.sh puts on the release, with a stand-in for GitHub (gh) and for Apple's checks.

    python3 tools/ci/test_publish.py

Nothing is uploaded, signed or fetched. An unsigned installer package must never get through."""
import hashlib, json, os, subprocess, tempfile, unittest, zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
OLD, NEW, TEAM = "a" * 40, "b" * 40, "TEAM123456"
GH = r'''#!/bin/bash
echo "$*" >> "$FAKE/calls"
case "$1 $2" in
"release view") [ -f "$FAKE/preview.json" ] || { echo "release not found" >&2; exit 1; }
    echo '{"assets":[{"name":"preview.json"},{"name":"AV-Gen-Installer.pkg"}]}' ;;
"release download") while [ $# -gt 0 ]; do [ "$1" = --dir ] && cp "$FAKE/preview.json" "$2/"; shift; done ;;
"api repos/"*) echo behind ;;
"release create" | "release edit") while [ $# -gt 0 ]; do [ "$1" = --notes-file ] && cp "$2" "$FAKE/notes.md"; shift; done ;;
esac
'''
# What macOS says of a package signed by TEAM and notarized, unless FAKE/unsigned or FAKE/no-ticket is there.
PKGUTIL = r'''#!/bin/bash
[ -f "$FAKE/unsigned" ] && { echo '   Status: no signature'; exit 1; }
printf 'Package "x":\n   Status: signed by a developer certificate issued by Apple for distribution\n   Certificate Chain:\n    1. Developer ID Installer: Somebody (TEAM123456)\n'
'''
XCRUN = '#!/bin/bash\n[ ! -f "$FAKE/no-ticket" ]\n'
SPCTL = '#!/bin/bash\necho "x: accepted\nsource=Notarized Developer ID" >&2\n'


class Publish(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.dir, self.fake, tools = (os.path.join(self.tmp.name, n) for n in ("package", "fake", "bin"))
        for d in (self.dir, self.fake, tools):
            os.mkdir(d)
        for name, body in (("gh", GH), ("pkgutil", PKGUTIL), ("xcrun", XCRUN), ("spctl", SPCTL)):
            with open(os.path.join(tools, name), "w") as f:
                f.write(body)
            os.chmod(os.path.join(tools, name), 0o755)
        self.env = dict(os.environ, PATH=tools + ":" + os.environ["PATH"], FAKE=self.fake, GITHUB_REPOSITORY="o/r")

    def package(self, pkg=True, **changes):
        name = "AV-Gen-20260101-bbbbbbbbb-arm64.zip"
        path = os.path.join(self.dir, name)
        with zipfile.ZipFile(path, "w") as z:
            z.writestr("AV Gen.app/Contents/Resources/install.sh", "x")
        self.manifest = dict(version="0.3.142", commit=NEW, date="1 Jan 2026", file=name, size=os.path.getsize(path),
                             sha256=self.sha(path), minMacOS="26.0", teamId=TEAM, build="0.3.142")
        if pkg:
            path = os.path.join(self.dir, "AV-Gen-Installer.pkg")
            with open(path, "w") as f:
                f.write("a package")
            self.manifest.update(pkgFile="AV-Gen-Installer.pkg", pkgSize=os.path.getsize(path), pkgSha256=self.sha(path), pkgTeamId=TEAM)
        self.manifest.update(changes)
        with open(os.path.join(self.dir, "preview.json"), "w") as f:
            json.dump(self.manifest, f)

    @staticmethod
    def sha(path):
        with open(path, "rb") as f:
            return hashlib.sha256(f.read()).hexdigest()

    def mark(self, name, text=""):
        with open(os.path.join(self.fake, name), "w") as f:
            f.write(text)

    def run_it(self, *args):
        r = subprocess.run([os.path.join(HERE, "publish-preview.sh"), *args, self.dir], env=self.env, text=True,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        calls = os.path.join(self.fake, "calls")
        lines = []
        if os.path.exists(calls):
            with open(calls) as f:
                lines = f.read().splitlines()
        return r.returncode, r.stdout, [line for line in lines if " upload " in line]

    def refused(self, why):
        rc, text, uploads = self.run_it()
        self.assertNotEqual(rc, 0, text)
        self.assertIn(why, text)
        self.assertEqual(uploads, [])

    def test_app_then_package_then_manifest(self):
        self.package()
        rc, text, uploads = self.run_it()
        self.assertEqual(rc, 0, text)
        self.assertEqual([os.path.basename(u.split()[3]) for u in uploads],
                         [self.manifest["file"], "AV-Gen-Installer.pkg", "preview.json"])
        with open(os.path.join(self.fake, "notes.md")) as f:
            notes = f.read()
        self.assertIn("download AV-Gen-Installer.pkg, double-click it", notes)
        self.assertIn("AV-Gen-Installer.pkg (version 0.3.142, commit bbbbbbbbb): " + self.manifest["pkgSha256"], notes)

    def test_without_the_certificate_the_app_goes_alone(self):
        self.package(pkg=False)
        rc, text, uploads = self.run_it()
        self.assertEqual(rc, 0, text)
        self.assertIn("No double-click installer", text)
        self.assertEqual(len(uploads), 2)

    def test_a_package_marked_unsigned(self):
        self.package(pkgTeamId="")
        self.refused("not signed with a Developer ID Installer")
        rc, text, uploads = self.run_it("--dry-run")
        self.assertEqual((rc, uploads), (0, []), text)

    def test_an_unsigned_package_whose_manifest_says_it_is_signed(self):
        self.package()
        self.mark("unsigned")
        self.refused("not signed")

    def test_signed_by_another_team(self):
        self.package(teamId="OTHER12345", pkgTeamId="OTHER12345")
        self.refused("not signed by team OTHER12345")

    def test_no_ticket(self):
        self.package()
        self.mark("no-ticket")
        self.refused("no stapled ticket")

    def test_a_changed_package(self):
        self.package(pkgSha256="0" * 64)
        self.refused("pkgSha256")

    def test_a_package_the_manifest_does_not_name(self):
        self.package(pkg=False)
        with open(os.path.join(self.dir, "AV-Gen-Installer.pkg"), "w") as f:
            f.write("x")
        self.refused("does not name")

    def test_a_number_that_is_not_a_published_one(self):
        for version in ("0.3.142+local", "0.3.0+shallow", "0.3.0+nogit"):
            self.package(version=version)
            self.refused("is not a published kind")

    def test_the_build_number_must_rise(self):
        self.package()
        for was, good in (("0.3.142", False), ("0.3.143", False), ("0.3.1000", False), ("0.4.1", False), ("1.0.0", False),
                          ("0.3.141", True), ("0.3.99", True), ("0.2.900", True)):
            self.mark("preview.json", json.dumps({"commit": OLD, "build": was}))
            if good:
                self.assertEqual(self.run_it()[0], 0, was)
            else:
                self.refused("not higher")


if __name__ == "__main__":
    unittest.main()
