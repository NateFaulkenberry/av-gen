#!/usr/bin/env python3
"""The signed update feed (tools/ci/sign-feed.sh, check-feed.sh) and the signing of an app that carries Sparkle (sign-app.sh), with
Sparkle's real tool and throwaway keys in files (ADR-3417).

    AVGEN_SPARKLE_DIR=<unpacked Sparkle release> python3 tools/ci/test_feed.py

No certificate, no Keychain, nothing fetched. It needs swift."""
import hashlib, json, os, re, shutil, subprocess, sys, tempfile, unittest, zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
SPARKLE = os.environ.get("AVGEN_SPARKLE_DIR", "")
NEWS = '{"version": "0.3.142", "entries": [{"version": "0.3.142", "date": "2026-01-01", "text": "Grass & <moss> bend."}]}'


def run(*args, **env):
    return subprocess.run(list(args), env=dict(os.environ, GITHUB_REPOSITORY="o/r", **env), text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)


class Feed(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp(prefix="avgen-feed-")
        cls.addClassCleanup(shutil.rmtree, cls.tmp)
        cls.key, cls.other = (cls.new_key(name) for name in ("one", "two"))
        cls.dir = cls.tmp + "/signed"
        os.mkdir(cls.dir)
        cls.zip = cls.dir + "/AV-Gen-20260101-bbbbbbbbb-arm64.zip"
        with zipfile.ZipFile(cls.zip, "w") as z:
            z.writestr("AV Gen.app/Contents/Resources/whats-new.json", NEWS)
        with open(cls.zip, "rb") as f:
            data = f.read()
        cls.manifest = cls.dir + "/latest.json"
        with open(cls.manifest, "w") as f:
            json.dump(dict(version="0.3.142", build="0.3.142", minMacOS="26.0", file=os.path.basename(cls.zip), size=len(data),
                           sha256=hashlib.sha256(data).hexdigest()), f)
        cls.feed = cls.dir + "/appcast.xml"
        cls.said = cls.sign(cls.key)
        with open(cls.feed) as f:
            cls.text = f.read()

    @classmethod
    def new_key(cls, name):
        """(private key, file with the public key)"""
        private, public = cls.tmp + "/private-" + name, cls.tmp + "/public-" + name
        r = run("swift", HERE + "/ed25519.swift", "new", private)
        with open(public, "w") as f:
            f.write(r.stdout)
        with open(private) as f:
            return f.read().strip(), public

    @classmethod
    def sign(cls, key, public=None):
        return run(HERE + "/sign-feed.sh", cls.dir, SPARKLE_ED_KEY=key[0], AVGEN_UPDATE_PUBLIC_KEY=public or key[1], AVGEN_SIGN_IDENTITY="")

    def check(self, feed=None, zip=None, key=None, text=None):
        if text is not None:
            feed = self.tmp + "/changed.xml"
            with open(feed, "w") as f:
                f.write(text)
        r = run(HERE + "/check-feed.sh", feed or self.feed, self.manifest, zip or self.zip, (key or self.key)[1])
        return r.returncode, r.stdout

    def test_signed_and_checked(self):
        self.assertEqual(self.said.returncode, 0, self.said.stdout)
        self.assertNotIn(self.key[0], self.said.stdout)
        self.assertEqual(self.check()[0], 0)
        self.assertIn('url="https://github.com/o/r/releases/download/v0.3.142/AV-Gen-20260101-bbbbbbbbb-arm64.zip"', self.text)
        self.assertIn("Grass &amp; &lt;moss&gt; bend.", self.text)

    def test_every_change_is_noticed(self):
        for old, new in (("0.3.142", "0.3.999"), ("releases/download", "releases/elsewhere"), ("moss", "mosh"), ("com.avgen.avgen", "com.other.app")):
            self.assertIn(old, self.text)
            rc, said = self.check(text=self.text.replace(old, new))
            self.assertEqual(rc, 1)
            self.assertIn("the feed's signature does not verify", said)
        self.assertIn("not signed", self.check(text=self.text.split("<!-- sparkle-signatures")[0])[1])
        changed = self.tmp + "/changed.zip"
        with open(self.zip, "rb") as f:
            data = bytearray(f.read())
        data[40] ^= 1
        with open(changed, "wb") as f:
            f.write(data)
        self.assertIn("the archive's signature does not verify", self.check(zip=changed)[1])
        self.assertIn("signature does not verify", self.check(key=self.other)[1])

    def test_a_key_that_does_not_fit_the_apps_fails_here(self):
        before = self.text
        r = self.sign(self.other, public=self.key[1])
        self.assertNotEqual(r.returncode, 0)
        with open(self.feed) as f:
            self.assertEqual(f.read(), before)

    def test_without_a_key_there_is_no_feed_and_no_failure(self):
        for key, public in (("", self.key[1]), (self.key[0], self.tmp + "/none")):
            r = run(HERE + "/sign-feed.sh", self.dir, SPARKLE_ED_KEY=key, AVGEN_UPDATE_PUBLIC_KEY=public, AVGEN_SIGN_IDENTITY="")
            self.assertEqual(r.returncode, 0)
            self.assertIn("NO UPDATE FEED", r.stdout)

    def test_a_broken_key_is_never_printed(self):
        broken = self.key[0][:-5] + "@@@@@"
        r = self.sign((broken, self.key[1]))
        self.assertNotEqual(r.returncode, 0)
        self.assertNotIn(broken, r.stdout)


class App(unittest.TestCase):
    maxDiff = None

    """sign-app.sh, ad hoc: Sparkle inside, and the rehearsal's one extra permission."""

    def test_an_app_with_sparkle_in_it(self):
        tmp = tempfile.mkdtemp(prefix="avgen-sign-")
        self.addCleanup(shutil.rmtree, tmp)
        app = tmp + "/stage/AV Gen.app/Contents"
        for d in ("MacOS", "Resources", "Frameworks"):
            os.makedirs(app + "/" + d)
        inside = app + "/Frameworks/Sparkle.framework"
        shutil.copytree(SPARKLE + "/Sparkle.framework", inside, symlinks=True,
                        ignore=lambda d, names: [n for n in names if n in ("Headers", "PrivateHeaders", "Modules", "XPCServices") or (d.endswith("/B") and n == "_CodeSignature")])
        with open(tmp + "/a.c", "w") as f:
            f.write('#include <dlfcn.h>\n#include <stdio.h>\nint main(int n, char** v) {\n'
                    'if (!dlopen(v[1], RTLD_NOW)) { puts(dlerror()); return 1; } puts("loaded"); return 0; }\n')
        subprocess.run(["cc", tmp + "/a.c", "-o", app + "/MacOS/avgen"], check=True)
        with open(app + "/Info.plist", "w") as f:
            f.write('<plist version="1.0"><dict><key>CFBundleIdentifier</key><string>com.avgen.avgen</string><key>CFBundleExecutable</key><string>avgen</string>'
                    "<key>CFBundlePackageType</key><string>APPL</string><key>CFBundleVersion</key><string>0.3.142</string></dict></plist>")
        os.mkdir(tmp + "/handoff")
        with open(tmp + "/handoff/meta.json", "w") as f:
            json.dump(dict(version="0.3.142", commit="b" * 40, stamp="20260101", date="1 Jan 2026", minMacOS="26.0"), f)
        subprocess.run(["ditto", "-c", "-k", "--keepParent", "AV Gen.app", tmp + "/handoff/unsigned.zip"], cwd=tmp + "/stage", check=True)
        r = run(HERE + "/sign-app.sh", tmp + "/handoff", tmp + "/out", AVGEN_SIGN_IDENTITY="-")
        self.assertEqual(r.returncode, 0, r.stdout)
        subprocess.run(["ditto", "-x", "-k", tmp + "/out/AV-Gen-20260101-bbbbbbbbb-arm64.zip", tmp + "/again"], check=True)
        signed = tmp + "/again/AV Gen.app"
        self.assertEqual(run("codesign", "--verify", "--deep", "--strict", signed).returncode, 0)
        for part in ("", "/Contents/Frameworks/Sparkle.framework", "/Contents/Frameworks/Sparkle.framework/Versions/B/Autoupdate",
                     "/Contents/Frameworks/Sparkle.framework/Versions/B/Updater.app"):
            said = run("codesign", "-dvv", signed + part).stdout
            self.assertRegex(said, r"flags=0x\w+\(adhoc,runtime\)", part)
        library = signed + "/Contents/Frameworks/Sparkle.framework/Sparkle"
        # The library loads, which without the extra permission it would not (so the check above can fail).
        self.assertEqual(run(signed + "/Contents/MacOS/avgen", library).stdout, "loaded\n")
        subprocess.run(["codesign", "--force", "--options", "runtime", "--sign", "-", signed], check=True, stderr=subprocess.DEVNULL)
        # A Mac with System Integrity Protection off, as GitHub's are, checks nobody's libraries: there it loads either way.
        if "status: enabled" in run("csrutil", "status").stdout:
            self.assertIn("different Team IDs", run(signed + "/Contents/MacOS/avgen", library).stdout)

    def test_only_the_rehearsal_has_it(self):
        with open(HERE + "/../../cmake/avgen.entitlements") as f:
            self.assertNotIn("library-validation", f.read())
        with open(HERE + "/sign-app.sh") as f:
            text = f.read()
        self.assertEqual(re.findall(r'if \[ "\$ADHOC" = 1 \]; then\n    cp "\$ENTITLEMENTS"', text).__len__(), 1)
        self.assertEqual(text.count("Add :$LOOSE"), 1)


if __name__ == "__main__":
    if not os.path.exists(SPARKLE + "/bin/sign_update"):
        sys.exit("test_feed: set AVGEN_SPARKLE_DIR to an unpacked Sparkle release (cmake/Sparkle.cmake names it)")
    unittest.main()
