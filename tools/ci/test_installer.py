#!/usr/bin/env python3
"""Checks install.sh: both choices, moving from one to the other, updating, removing, and what it says when it cannot go on.

    python3 tools/ci/test_installer.py [-v] [TestCase.test_name]

Nothing is installed on this Mac. Each check gets a folder of its own with a home, an Applications folder, a small
stand-in app and stand-ins for every program that would reach the network, a password or another tool. They write down
that they were called. install.sh runs from a copy whose fixed places (/Applications, /opt/homebrew, the Trash) point into
that folder, inside a sandbox that cannot write anywhere else.
"""
import hashlib
import html
import json
import os
import pty
import re
import select
import shutil
import subprocess
import tempfile
import time
import unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
SCRIPT = os.environ.get("INSTALL_SH", os.path.join(ROOT, "install.sh"))
A, B, BAD = "a" * 40, "b" * 40, "c" * 40
VERSION = {A: "0.0.9", B: "0.0.10", BAD: "0.0.11"}
OTHER_TOOLS = ("brew", "git", "gh", "xcode-select", "xcrun", "uv", "claude", "agy")  # the last three: only when a check puts them there
SECRET = "somebody@example.com"  # what `agy login --status` prints: it must never be shown or kept

STUB_C = """
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
int main(int argc, char** argv) {
    if (argc > 1 && !strcmp(argv[1], "--check-install")) { puts("{}"); return BAD; }
    // --prepare: says it was run, in the bench's list of calls; `prepare-fails` and `prepare-silent` are its bad days.
    if (argc > 1 && !strcmp(argv[1], "--prepare")) {
        char name[4096];
        const char* bench = getenv("BENCH");
        snprintf(name, sizeof(name), "%s/calls", bench);
        FILE* calls = fopen(name, "a");
        fputs("avgen --prepare\\n", calls);
        fclose(calls);
        snprintf(name, sizeof(name), "%s/prepare-silent", bench);
        if (access(name, F_OK) == 0) { sleep(40); return 0; }
        puts("preparing AV Gen");
        snprintf(name, sizeof(name), "%s/prepare-fails", bench);
        return access(name, F_OK) == 0 ? 9 : 0;
    }
    puts("avgen " VERSION);
    return 0;
}
"""

SHIMS = {
    "curl": r'''
out=""; url=""; prev=""
for a in "$@"; do [ "$prev" = -o ] && out=$a; case "$a" in https://*|file://*) url=$a ;; esac; prev=$a; done
echo "curl $url" >> "$BENCH/calls"
case "$url" in
  file://*) exec /usr/bin/curl "$@" ;;
  *) [ -e "$BENCH/offline" ] && exit 6 ;;
esac
case "$url" in
  https://github.com) exit 0 ;;
  */cask/blackhole-2ch.json) cat "$BENCH/blackhole.json" > "$out" ;;
  https://maker.example/BlackHole.pkg) cat "$BENCH/BlackHole.pkg" > "$out" ;;
  https://claude.ai/install.sh) echo 'mkdir -p "$HOME/.local/bin"; cp "$BENCH/fake-claude" "$HOME/.local/bin/claude"' ;;
  */manifests/darwin_arm64.json) cat "$BENCH/agy.json" > "$out" ;;
  https://google.example/agy.tar.gz) cat "$BENCH/agy.tar.gz" > "$out" ;;
  *) echo "no such page in the test: $url" >&2; exit 22 ;;
esac''',
    "sw_vers": 'cat "$BENCH/os"',
    "sysctl": r'''
case "$*" in
  *proc_translated*) echo 0 ;; *brand_string*) echo "Apple M4 Max" ;; *memsize*) cat "$BENCH/memory" ;; *ncpu*) echo 16 ;;
esac''',
    "system_profiler": r'''
case "$*" in
  *Audio*) cat "$BENCH/audio" 2>/dev/null ;;
  *) printf '      Total Number of Cores: 40\n          Resolution: 3456 x 2234\n' ;;
esac''',
    "diskutil": '''echo '<?xml version="1.0"?><plist version="1.0"><dict><key>TotalSize</key><integer>1995000000000</integer></dict></plist>' ''',
    "df": r'''printf 'x\nx 1 1 %s 1\n' "$(cat "$BENCH/free")"''',
    "pmset": "echo AC",
    "id": '[ "${1:-}" = -Gn ] && echo staff admin || exec /usr/bin/id "$@"',
    "pgrep": '[ -e "$BENCH/running" ]',
    "getconf": 'echo "$BENCH/caches/"',
    "pkgutil": 'echo "pkgutil $*" >> "$BENCH/calls"; cat "$BENCH/signature"; exit "$(cat "$BENCH/signature-rc")"',
    "sudo": 'echo "sudo $*" >> "$BENCH/calls"',
    "open": 'echo "open $*" >> "$BENCH/calls"; [ ! -e "$BENCH/no-terminal" ]',
    "osascript": 'echo "osascript $*" >> "$BENCH/calls"',
    "mktemp": 'exec /usr/bin/mktemp -d "$BENCH/tmp/XXXXXX"',
    "codesign": r'''
case "$*" in
  *antigravity) echo "codesign $*" >> "$BENCH/calls"; case "$1" in -dvv) echo "TeamIdentifier=$(cat "$BENCH/agy-team")" >&2 ;; esac ;;
  */bin/agy) case "$1" in -dvv) echo "TeamIdentifier=$(cat "$BENCH/agy-here-team")" >&2 ;; esac ;;
  *) exec /usr/bin/codesign "$@" ;;
esac''',
    "pbcopy": "cat > /dev/null",
    "nohup": 'exec "$@"',
    "trash": 'mkdir -p "$BENCH/trash"; echo "trash $1" >> "$BENCH/calls"; mv "$1" "$BENCH/trash/$(basename "$1") $$"',
}
SIGNED = """Package "BlackHole2ch.pkg":
   Status: signed by a developer certificate issued by Apple for distribution
   Notarization: trusted by the Apple notary service
   Certificate Chain:
    1. Developer ID Installer: Existential Audio Inc. (Q5C99V536K)
"""


def make_app(where, commit, bad=0):
    """A small, really signed (ad-hoc) AV Gen.app that starts and answers as the real one does."""
    app = os.path.join(where, "AV Gen.app")
    os.makedirs(app + "/Contents/MacOS")
    os.makedirs(app + "/Contents/Resources")
    source = os.path.join(where, "stub.c")
    with open(source, "w") as f:
        f.write(STUB_C)
    subprocess.run(["cc", "-DBAD=%d" % bad, '-DVERSION="%s"' % VERSION[commit], source, "-o", app + "/Contents/MacOS/avgen"], check=True)
    os.remove(source)
    with open(app + "/Contents/Info.plist", "w") as f:
        f.write('<?xml version="1.0"?><plist version="1.0"><dict><key>CFBundleIdentifier</key><string>com.avgen.avgen</string>'
                "<key>CFBundleExecutable</key><string>avgen</string><key>CFBundlePackageType</key><string>APPL</string>"
                "<key>CFBundleShortVersionString</key><string>%s</string><key>CFBundleVersion</key><string>%s</string>"
                "</dict></plist>" % (VERSION[commit], VERSION[commit]))
    with open(app + "/Contents/Resources/VERSION.json", "w") as f:
        json.dump({"engine": VERSION[commit], "revision": commit[:12]}, f)
    shutil.copy(SCRIPT, app + "/Contents/Resources/install.sh")
    subprocess.run(["codesign", "--force", "--sign", "-", app], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return app


class Bench(unittest.TestCase):
    maxDiff = None
    GEMINI = 1

    @classmethod
    def setUpClass(cls):
        cls.shared = os.path.realpath(tempfile.mkdtemp(prefix="avgen-installer-"))
        for commit, bad in ((A, 0), (B, 0), (BAD, 1)):
            rel = os.path.join(cls.shared, commit[0])
            work = rel + "-app"
            latest, own = rel + "/latest/download", rel + "/download/v" + VERSION[commit]  # as GitHub lays them out
            os.makedirs(latest)
            os.makedirs(own)
            os.makedirs(work)
            make_app(work, commit, bad)
            name = "AV-Gen-20261229-%s-arm64.zip" % commit[:9]
            subprocess.run(["ditto", "-c", "-k", "--keepParent", "AV Gen.app", os.path.join(own, name)], cwd=work, check=True)
            with open(os.path.join(own, name), "rb") as f:
                data = f.read()
            with open(latest + "/latest.json", "w") as f:
                json.dump({"version": VERSION[commit], "commit": commit, "date": "29 Dec 2026", "file": name, "size": len(data),
                           "sha256": hashlib.sha256(data).hexdigest(), "minMacOS": "26.0", "teamId": ""}, f)
            # Before any version had a release of its own, only the preview (tools/ci/publish-preview.sh).
            shutil.copytree(own, rel + "-only-preview/download/preview")
            shutil.copy(latest + "/latest.json", rel + "-only-preview/download/preview/preview.json")

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.shared)

    def setUp(self):
        self.d = os.path.realpath(tempfile.mkdtemp(prefix="avgen-installer-"))
        self.addCleanup(shutil.rmtree, self.d)
        for sub in ("home/.Trash", "home/Desktop", "bin", "Applications", "HAL", "homebrew/bin", "caches", "tmp"):
            os.makedirs(self.p(sub))
        for name, body in SHIMS.items():
            self.program("bin/" + name, body)
        for name in OTHER_TOOLS[:5]:
            self.program("bin/" + name, 'echo "%s $*" >> "$BENCH/calls"; exit 1' % name)
        self.put("os", "26.2\n")
        self.put("memory", "68719476736\n")
        self.put("free", "500000000\n")
        self.put("calls", "")
        self.put("signature", SIGNED)
        self.put("signature-rc", "0\n")
        self.blackhole(b"the maker's package")
        self.program("fake-claude", 'echo "claude $*" >> "$BENCH/calls"; [ "$1" = --version ] && echo "2.1.400 (Claude Code)"')
        self.google("1.6.5")
        self.put("agy-team", "EQHXZ8M8AV\n")
        self.put("agy-here-team", "EQHXZ8M8AV\n")  # of one that is installed
        self.release = A
        with open(SCRIPT) as f:
            text = f.read()
        # The fixed places, moved into this folder. Each must still be there, or the check would be of something else.
        for old, new in (("/opt/homebrew", self.p("homebrew")), ("/usr/bin/trash", self.p("bin/trash")),
                         ("$HOME/Applications", "$HOME/MyApplications"), ("/Applications", self.p("Applications")),
                         ("MyApplications", "Applications"), ("/Library/Audio/Plug-Ins/HAL", self.p("HAL")),
                         ("/usr/bin/caffeinate -i ", "")):
            self.assertIn(old, text)
            text = text.replace(old, new)
        self.assertIn("\nOFFER_GEMINI=1 ", text)
        self.put("install.sh", text.replace("\nOFFER_GEMINI=1 ", "\nOFFER_GEMINI=%d " % self.GEMINI))

    # ---- the bench

    def p(self, *parts):
        return os.path.join(self.d, *parts)

    def put(self, name, text):
        os.makedirs(os.path.dirname(self.p(name)), exist_ok=True)
        with open(self.p(name), "wb" if isinstance(text, bytes) else "w") as f:
            f.write(text)

    def get(self, name):
        with open(self.p(name)) as f:
            return f.read()

    def program(self, name, body):
        self.put(name, "#!/bin/bash\n" + body + "\n")
        os.chmod(self.p(name), 0o755)

    def blackhole(self, data, sha=None):
        self.put("BlackHole.pkg", data)
        self.put("blackhole.json", json.dumps({"url": "https://maker.example/BlackHole.pkg",
                                               "sha256": sha or hashlib.sha256(data).hexdigest()}))

    def fake_agy(self, where, version):
        self.program(where, """echo "agy $*" >> "$BENCH/calls"
case "$*" in
  --version) echo %s ;;
  "login --status") echo "Signed in as %s"; [ -e "$BENCH/google-signed-in" ] ;;
  "--no-server --output-format json -p /config") echo "%s"
    { pwd; ls -A; echo "update off: $AGY_CLI_DISABLE_AUTO_UPDATE"; } > "$BENCH/first-run"
    [ ! -e "$BENCH/first-run-hangs" ] || exec sleep 60
    [ ! -e "$BENCH/first-run-fails" ] || exit 1
    mkdir -p "$HOME/.gemini/antigravity-cli"; echo x > "$HOME/.gemini/antigravity-cli/installation_id" ;;
esac""" % (version, SECRET, SECRET))

    def google(self, version):
        self.fake_agy("google/antigravity", version)
        subprocess.run(["tar", "-czf", self.p("agy.tar.gz"), "-C", self.p("google"), "antigravity"], check=True)
        with open(self.p("agy.tar.gz"), "rb") as f:
            sha = hashlib.sha512(f.read()).hexdigest()
        self.put("agy.json", json.dumps({"version": version, "url": "https://google.example/agy.tar.gz", "sha512": sha}))

    def tools_for_blender(self):
        self.program("homebrew/bin/brew", """echo "brew $*" >> "$BENCH/calls"
case "$*" in
  *"install --cask blender"*) mkdir -p "$BENCH/Applications/Blender.app/Contents/MacOS"
    printf '#!/bin/bash\\n' > "$BENCH/Applications/Blender.app/Contents/MacOS/Blender"; chmod +x "$BENCH/Applications/Blender.app/Contents/MacOS/Blender" ;;
  shellenv) ;;
  *) exit 1 ;;
esac""")
        self.program("bin/uv", """echo "uv $*" >> "$BENCH/calls"
for a in "$@"; do last=$a; done
case "$*" in
  *clone*) mkdir -p "$last/mcp" ;;
  "tool install"*) printf '#!/x/python\\n' > "$HOME/.local/bin/blender-mcp"; chmod +x "$HOME/.local/bin/blender-mcp" ;;
esac""")

    def argv(self, args):
        profile = ('(version 1)(allow default)(deny file-write* (subpath "/"))(allow file-write* (subpath "%s")(subpath "/dev"))'
                   "(deny network*)" % self.d)
        return ["sandbox-exec", "-p", profile, "/bin/bash", self.p("install.sh")] + list(args)

    def env(self):
        return {"HOME": self.p("home"), "PATH": self.p("bin") + ":/usr/bin:/bin:/usr/sbin:/sbin", "TMPDIR": self.p("tmp"),
                "BENCH": self.d, "LANG": "en_US.UTF-8", "AVGEN_NO_PICTURE": "1", "TERM": "xterm-256color",
                "AVGEN_RELEASES_URL": "file://" + os.path.join(self.shared, self.release[0])}

    def once(self, *args):
        r = subprocess.run(self.argv(args), env=self.env(), cwd=self.p("home"), stdin=subprocess.DEVNULL,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120)
        return r.returncode, r.stdout.decode()

    def agent(self, answers, *cmd):
        """Plays Claude: runs until it is done or stuck. Gives the questions it was asked, and all it printed."""
        asked, text, extra = [], "", []
        for _ in range(40):
            rc, out = self.once("--agent", *cmd, *extra)
            text += out
            if rc not in (10, 11):
                return asked, rc, text
            kind, key = re.findall(r"^@@(ASK|PERSON) (\w+)", out, re.M)[-1]
            if kind == "PERSON":
                return asked, rc, text
            asked.append(key)
            if key not in answers:
                return asked, rc, text
            extra = ["--set", "%s=%s" % (key, answers[key])]
        self.fail("it never finished:\n" + text)

    def person(self, answers, *args, until=60):
        """Plays a person in a Terminal window. answers: (text of the question, what to type)."""
        left = list(answers)
        pid, fd = pty.fork()
        if pid == 0:
            os.chdir(self.p("home"))
            os.execvpe("sandbox-exec", self.argv(["--no-motion"] + list(args)), self.env())
        seen, new, began = "", "", time.time()
        while time.time() - began < until:
            if select.select([fd], [], [], 0.3)[0]:
                try:
                    data = os.read(fd, 65536)
                except OSError:
                    data = b""
                if not data:
                    break
                new += data.decode("utf-8", "replace")
                continue
            line = re.sub(r"\x1b\[[0-9;?]*[A-Za-z]", "", new).replace("\r", "").split("\n")[-1]
            if line.strip().startswith("?"):
                self.assertTrue(left, "a question nobody expected: " + line)
                self.assertIn(left[0][0], line)
                seen, new = seen + new, ""
                os.write(fd, (left.pop(0)[1] + "\n").encode())
            elif re.search(r"Press Return[^\n]*$", line):
                seen, new = seen + new, ""
                os.write(fd, b"\n")
        os.close(fd)
        _, status = os.waitpid(pid, 0)
        text = re.sub(r"\x1b\[[0-9;?]*[A-Za-z]", "", seen + new).replace("\r", "")
        self.assertEqual(left, [], "questions that never came:\n" + text)
        return os.WEXITSTATUS(status), text

    def calls(self, name):
        return [c for c in self.get("calls").split("\n") if c.split(" ")[0] == name]

    def assert_no_other_tools(self, text=""):
        for tool in OTHER_TOOLS:
            self.assertEqual(self.calls(tool), [], "AV Gen only must not touch " + tool)
        self.assertNotRegex(text, r"Blender|Houdini|Homebrew|Adobe|Command Line Tools")

    def app(self):
        return self.p("Applications/AV Gen.app")

    def installed(self):
        return os.path.exists(self.app() + "/Contents/MacOS/avgen")

    def downloads(self):
        return [c for c in self.calls("curl") if c.endswith(".zip")]

    ONLY = {"setup": "only", "assistant": "none", "accept_prerelease": "yes", "blackhole": "no"}
    ALL = {"setup": "everything", "assistant": "none", "accept_prerelease": "yes", "build_self": "no", "app_blender": "no",
           "app_houdini": "no", "blackhole": "no", "adobe_page": "no"}


class Only(Bench):
    def test_asks_three_things_and_touches_no_other_tool(self):
        asked, rc, text = self.agent(self.ONLY)
        self.assertEqual((asked, rc), (["setup", "assistant", "accept_prerelease", "blackhole"], 0), text)
        self.assertTrue(self.installed())
        self.assertIn("@@DONE", text)
        self.assertIn("needs Claude Code", text)
        self.assertNotIn("Google", text.split("@@ASK accept_prerelease")[1])
        self.assertIn("avgen setup", text)
        self.assertNotIn("Multi-Output", text)
        self.assert_no_other_tools(text.split("@@ASK accept_prerelease")[1])
        self.assertEqual(self.calls("sudo"), [])

    def test_blackhole_is_checked_then_left_to_the_person(self):
        _, rc, text = self.agent(dict(self.ONLY, blackhole="yes"))
        self.assertEqual(rc, 11, text)
        self.assertIn("@@PERSON blackhole", text)
        self.assertIn("sudo installer -pkg", text)
        self.assertEqual(self.calls("brew"), [])

    def test_blackhole_routing_is_explained_when_it_is_there(self):
        os.makedirs(self.p("HAL/BlackHole2ch.driver"))
        self.put("audio", "BlackHole 2ch\n")
        asked, rc, text = self.agent(self.ONLY)
        self.assertEqual((asked, rc), (["setup", "assistant", "accept_prerelease"], 0), text)
        self.assertIn("Multi-Output", text)

    def test_a_damaged_or_wrongly_signed_blackhole_is_refused(self):
        self.blackhole(b"something else", sha="0" * 64)
        _, _, text = self.agent(dict(self.ONLY, blackhole="yes"))
        self.assertIn("checksum is wrong", text)
        self.assertNotIn("sudo installer", text)
        self.blackhole(b"something else")
        self.put("signature", SIGNED.replace("Q5C99V536K", "AAAAAAAAAA"))
        _, _, text = self.agent({"add": "blackhole"})
        self.assertIn("not signed by its maker", text)
        self.assertNotIn("sudo installer", text)

    def test_little_space_is_enough(self):
        self.put("free", "9000000\n")
        asked, rc, _ = self.agent(self.ONLY)
        self.assertEqual((asked, rc), (["setup", "assistant", "accept_prerelease", "blackhole"], 0))

    def test_a_copy_built_earlier_stays_and_the_ready_app_is_used(self):
        self.put("home/.avgen-install/way", "build\n")
        self.put("home/.avgen-install/answers/build_self", "yes")
        asked, rc, text = self.agent(self.ONLY)
        self.assertEqual(rc, 0, text)
        self.assertNotIn("build_self", asked)
        self.assertTrue(self.installed())
        self.assert_no_other_tools()

    def test_a_person_in_terminal(self):
        rc, text = self.person([("1 to 2", "3"), ("1 to 2", "1"), ("Which assistant", "4"), ("continue", "yes"), ("BlackHole 2ch", "no"), ("Open AV Gen now", "no")])
        self.assertEqual(rc, 0, text)
        self.assertLess(text.index("Checking your Mac"), text.index("What to install"))
        self.assertLess(text.index("What to install"), text.index("pre-release software"))
        self.assertIn("5/5", text)
        self.assertTrue(self.installed())
        self.assert_no_other_tools(text.split("Before we start")[1])
        # Going through it all again, Return means what was chosen before.
        rc, text = self.person([("Type numbers", "7"), ("Type numbers", ""), ("1 to 2", ""), ("Which assistant", ""), ("continue", "yes"),
                                ("BlackHole 2ch", ""), ("Open AV Gen now", "no")])
        self.assertEqual(rc, 0, text)
        self.assertEqual(self.get("home/.avgen-install/setup").strip(), "only")

    def test_an_installation_that_was_stopped_carries_on(self):
        self.agent(dict(self.ONLY, blackhole="yes"))
        asked, rc, text = self.agent({}, "--set", "blackhole=no")
        self.assertEqual((asked, rc), ([], 0), text)


class Everything(Bench):
    def test_asks_what_it_always_asked(self):
        asked, rc, text = self.agent(self.ALL)
        self.assertEqual((asked, rc), (["setup", "assistant", "accept_prerelease", "build_self", "app_blender", "app_houdini",
                                        "blackhole", "adobe_page"], 0), text)
        self.assertTrue(self.installed())

    def test_from_only_to_everything_keeps_what_is_there(self):
        self.agent(self.ONLY)
        os.utime(self.app() + "/Contents/MacOS/avgen", (1000, 1000))
        asked, rc, text = self.agent(self.ALL, "--set", "setup=everything")
        self.assertEqual((asked, rc), (["build_self", "app_blender", "app_houdini", "adobe_page"], 0), text)
        self.assertEqual(len(self.downloads()), 1)
        self.assertEqual(os.stat(self.app() + "/Contents/MacOS/avgen").st_mtime, 1000)
        self.assertEqual(self.get("home/.avgen-install/setup").strip(), "everything")

    def test_somebody_from_before_the_choice_gets_everything_suggested(self):
        self.put("home/.avgen-install/way", "app\n")
        self.put("home/.avgen-install/answers/accept_claude", "yes")
        asked, _, text = self.agent({})
        self.assertEqual(asked, ["setup"])
        self.assertIn("suggested: everything", text)
        _, _, text = self.agent({"setup": "everything"})
        self.assertIn("suggested: claude", text)

    def test_little_space_is_said(self):
        self.put("free", "9000000\n")
        asked, _, _ = self.agent(dict(self.ALL, below_minimum="no"))
        self.assertEqual(asked[-1], "below_minimum")


class Refusals(Bench):
    def nothing_changed(self):
        self.assertFalse(self.installed())
        self.assertFalse(os.path.exists(self.p("home/.local/bin/avgen")))

    def test_an_answer_that_is_not_one_is_asked_again(self):
        asked, rc, _ = self.agent({}, "--set", "setup=banana")
        self.assertEqual((asked, rc), (["setup"], 10))

    def test_no_to_the_terms_stops_and_is_asked_again(self):
        for setup in ("only", "everything"):
            asked, rc, text = self.agent({"assistant": "none", "accept_prerelease": "no"}, "--set", "setup=" + setup)
            asked = [a for a in asked if a != "assistant"]
            self.assertEqual((asked, rc), (["accept_prerelease"], 1), text)
            self.nothing_changed()

    def test_a_weak_mac_can_be_refused(self):
        self.put("memory", "8589934592\n")
        asked, rc, text = self.agent({"below_minimum": "no"})
        self.assertEqual((asked, rc), (["below_minimum"], 1), text)
        self.nothing_changed()

    def test_no_network(self):
        self.put("offline", "")
        asked, rc, text = self.agent(self.ONLY)
        self.assertEqual((asked, rc), ([], 1))
        self.assertIn("cannot be reached", text)
        self.nothing_changed()

    def test_an_old_macos(self):
        self.put("os", "15.6\n")
        asked, rc, text = self.agent(self.ONLY)
        self.assertEqual((asked, rc), ([], 1))
        self.assertIn("needs macOS 26 or newer, and this Mac has 15.6", text)
        self.nothing_changed()

    def test_av_gen_is_running(self):
        self.agent(self.ONLY)
        self.release = B
        self.put("running", "")
        _, rc, text = self.agent({}, "update", "--set", "update_now=yes")
        self.assertEqual(rc, 1)
        self.assertIn("AV Gen is running", text)


class Later(Bench):
    def test_update_and_a_broken_update(self):
        self.agent(self.ONLY)
        self.release = B
        asked, rc, text = self.agent({"update_now": "yes"}, "update")
        self.assertEqual((asked, rc), (["update_now"], 0), text)
        self.assertEqual(self.get("home/.avgen-install/commit"), B)
        self.release = BAD
        _, rc, text = self.agent({"update_now": "yes"}, "update")
        self.assertEqual(rc, 1)
        self.assertIn("the one you had is back", text)
        self.assertIn(B[:12], self.get("Applications/AV Gen.app/Contents/Resources/VERSION.json"))
        self.assert_no_other_tools()

    def test_going_back_and_forward(self):
        self.agent(self.ONLY)
        _, rc, text = self.agent({}, "previous")
        self.assertEqual(rc, 1)
        self.assertIn("No version from before", text)
        self.release = B
        self.agent({"update_now": "yes"}, "update")
        version = "Applications/AV Gen.app/Contents/Resources/VERSION.json"
        asked, rc, text = self.agent({"go_back": "no"}, "previous")
        self.assertEqual((asked, rc), (["go_back"], 0), text)
        self.assertIn(B[:12], self.get(version))
        asked, rc, text = self.agent({"go_back": "yes"}, "previous")
        self.assertEqual((asked, rc), (["go_back"], 0), text)
        self.assertIn(A[:12], self.get(version))
        self.assertEqual(self.get("home/.avgen-install/held-back").strip(), "0.0.10")
        # Asked for by hand, the update says which one it is, and still does it.
        asked, rc, text = self.agent({"update_now": "yes"}, "update")
        self.assertEqual((asked, rc), (["update_now"], 0), text)
        self.assertIn("went back from", text)
        self.assertIn(B[:12], self.get(version))

    def test_a_damaged_kept_version_is_not_put_back(self):
        self.agent(self.ONLY)
        self.release = B
        self.agent({"update_now": "yes"}, "update")
        with open(self.p("home/.avgen-install/previous/AV Gen.app/Contents/MacOS/avgen"), "a") as f:
            f.write("x")
        _, rc, text = self.agent({"go_back": "yes"}, "previous")
        self.assertEqual(rc, 1, text)
        self.assertIn(B[:12], self.get("Applications/AV Gen.app/Contents/Resources/VERSION.json"))

    def test_a_lower_version_is_never_put_over_a_higher_one(self):
        self.release = B
        self.agent(self.ONLY)
        self.release = A  # B was taken back
        for command in ("update", "install"):
            asked, rc, text = self.agent(self.ONLY, *([command] if command == "update" else []))
            self.assertNotIn("update_now", asked)
            self.assertIn(B[:12], self.get("Applications/AV Gen.app/Contents/Resources/VERSION.json"), text)
        self.assertNotIn("update", re.findall(r"^  \[.\] ([\w-]+):", text, re.M))

    def test_only_a_preview_is_out(self):
        env = self.env
        self.env = lambda: dict(env(), AVGEN_RELEASES_URL="file://" + os.path.join(self.shared, self.release[0] + "-only-preview"))
        self.agent(self.ONLY)
        self.assertIn(A[:12], self.get("Applications/AV Gen.app/Contents/Resources/VERSION.json"))
        self.release = B
        _, rc, text = self.agent({"update_now": "yes"}, "update")
        self.assertEqual(rc, 0, text)
        self.assertIn("releases/tag/preview", text)
        self.assertIn(B[:12], self.get("Applications/AV Gen.app/Contents/Resources/VERSION.json"))

    def test_an_app_put_there_by_hand_is_known_by_its_own_version(self):
        shutil.copytree(os.path.join(self.shared, "a-app/AV Gen.app"), self.app())
        _, rc, text = self.agent({}, "update")
        self.assertEqual(rc, 0, text)
        self.assertIn("up to date", text)

    def test_an_app_that_cannot_be_replaced_says_who_can(self):
        self.agent(self.ONLY)
        self.release = B
        os.chmod(self.app(), 0o555)
        _, rc, text = self.agent({"update_now": "yes"}, "update")
        os.chmod(self.app(), 0o755)
        self.assertEqual(rc, 1)
        self.assertIn("AV Gen Installer", text)

    def uninstall_list(self):
        self.program("homebrew/bin/brew", 'echo "brew $*" >> "$BENCH/calls"; [ "$1" = list ]')
        os.makedirs(self.p("Applications/Blender.app"))
        _, text = self.once("--agent", "uninstall")
        return re.findall(r"^  \[.\] ([\w-]+):", text, re.M), text

    def test_only_lists_no_tool_it_never_had(self):
        self.agent(self.ONLY)
        ids, text = self.uninstall_list()
        self.assertEqual(ids, ["app-ready", "starters", "projects"], text)
        self.assertEqual(self.calls("brew"), [])

    def test_only_after_everything_still_lists_what_was_added(self):
        self.agent(self.ALL)
        self.put("home/.avgen-install/installed/blender", "")
        self.agent({}, "--set", "setup=only")
        ids, _ = self.uninstall_list()
        self.assertIn("blender", ids)
        self.assertNotIn("cmake", ids)

    def test_everything_lists_the_tools(self):
        self.agent(self.ALL)
        ids, _ = self.uninstall_list()
        self.assertIn("blender", ids)

    def test_uninstall_removes_it_and_asks_afresh_next_time(self):
        self.agent(self.ONLY)
        _, rc, text = self.agent({"remove": "app-ready,starters", "remove_sure": "yes"}, "uninstall")
        self.assertEqual(rc, 0, text)
        self.assertFalse(self.installed())
        self.assertFalse(os.path.exists(self.p("home/.local/bin/avgen")))
        self.assertFalse(os.path.exists(self.p("home/.avgen-install/way")))
        asked, _, _ = self.agent({})
        self.assertEqual(asked, ["setup"])


class Rehearsal(Bench):
    def tree(self):
        return sorted(os.path.join(a, n) for a, _, names in os.walk(self.p("home")) for n in names) + os.listdir(self.p("Applications"))

    def test_changes_nothing(self):
        before = self.tree()
        for setup, answers in (("only", self.ONLY), ("everything", self.ALL)):
            shutil.rmtree(self.p("tmp/avgen-rehearsal"), ignore_errors=True)
            asked, rc, text = self.agent(answers, "--rehearse")
            self.assertEqual(rc, 0, text)
            self.assertEqual(self.tree(), before)
            self.assertEqual(asked, ["setup", "assistant", "accept_prerelease", "blackhole"] if setup == "only" else
                             ["setup", "assistant", "accept_prerelease", "build_self", "app_blender", "app_houdini",
                              "blackhole", "adobe_page"])
            if setup == "only":
                self.assert_no_other_tools(text.split("@@ASK accept_prerelease")[1])


class FromPackage(Bench):
    """What the .pkg's scripts run as the logged-in person, once the app is in Applications."""

    def setUp(self):
        super().setUp()
        shutil.copytree(os.path.join(self.shared, "a-app/AV Gen.app"), self.app())

    def test_app_only(self):
        rc, text = self.once("from-package", "app")
        self.assertEqual(rc, 0, text)
        self.assertEqual(self.get("home/.avgen-install/setup").strip(), "only")
        self.assertTrue(os.access(self.p("home/.local/bin/avgen"), os.X_OK))
        self.assertEqual(self.calls("open") + self.calls("curl"), [])
        self.assert_no_other_tools()
        _, rc, text = self.agent({}, "update")
        self.assertIn("up to date", text)

    def prepared(self):  # the preparation runs on its own: give it a moment to have written that it was called
        for _ in range(100):
            if "avgen --prepare" in self.get("calls"):
                break
            time.sleep(0.05)
        return [c for c in self.calls("avgen") if c == "avgen --prepare"]

    def test_app_only_prepares_the_first_start(self):
        self.assertEqual(self.once("from-package", "app")[0], 0)
        self.assertEqual(len(self.prepared()), 1)
        self.assertEqual(self.get("home/.avgen-install/prepare.log"), "preparing AV Gen\n")

    def test_a_preparation_that_fails_does_not_fail_the_installation(self):
        self.put("prepare-fails", "")
        rc, text = self.once("from-package", "app")
        self.assertEqual(rc, 0, text)
        self.assertEqual(len(self.prepared()), 1)

    def test_a_preparation_that_says_nothing_is_waited_for_only_so_long(self):
        self.put("prepare-silent", "")
        began = time.monotonic()
        rc, text = self.once("from-package", "app")
        self.assertEqual(rc, 0, text)
        self.assertGreater(time.monotonic() - began, 19)
        self.assertLess(time.monotonic() - began, 35)

    def test_a_rehearsal_prepares_nothing(self):
        self.assertEqual(self.once("--rehearse", "from-package", "app")[0], 0)
        time.sleep(0.3)
        self.assertEqual(self.calls("avgen"), [])

    def test_app_only_makes_the_projects_folder(self):
        rc, text = self.once("from-package", "app")
        self.assertEqual(rc, 0, text)
        self.assertEqual(os.listdir(self.p("home/Documents/AV Gen")), [])

    def test_a_projects_folder_that_is_there_is_left_alone(self):
        self.put("home/Documents/AV Gen/Harbour.avgen/project.json", "{}")
        folder = self.p("home/Documents/AV Gen")
        os.chmod(folder, 0o700)
        before = os.stat(folder)
        self.assertEqual(self.once("from-package", "app")[0], 0)
        after = os.stat(folder)
        self.assertEqual((after.st_ino, after.st_mode, after.st_mtime_ns), (before.st_ino, before.st_mode, before.st_mtime_ns))
        self.assertEqual(self.get("home/Documents/AV Gen/Harbour.avgen/project.json"), "{}")

    def test_a_documents_folder_that_refuses_does_not_stop_the_installation(self):
        os.makedirs(self.p("home/Documents"))
        os.chmod(self.p("home/Documents"), 0o500)
        self.addCleanup(os.chmod, self.p("home/Documents"), 0o700)
        rc, text = self.once("from-package", "app")
        self.assertEqual(rc, 0, text)
        self.assertEqual(os.listdir(self.p("home/Documents")), [])
        self.assertEqual(self.get("home/.avgen-install/way").strip(), "app")
        self.assertTrue(os.access(self.p("home/.local/bin/avgen"), os.X_OK))

    def test_a_rehearsal_makes_no_projects_folder(self):
        self.assertEqual(self.once("--rehearse", "from-package", "app")[0], 0)
        self.assertFalse(os.path.exists(self.p("home/Documents")))

    def test_app_again_keeps_everything(self):
        self.put("home/.avgen-install/setup", "everything\n")
        self.once("from-package", "app")
        self.assertEqual(self.get("home/.avgen-install/setup").strip(), "everything")

    def test_everything_opens_the_guide_with_the_choice_made(self):
        self.once("from-package", "app")
        rc, text = self.once("from-package", "everything", "agreed")
        self.assertEqual(rc, 0, text)
        opened = self.calls("open")
        self.assertEqual(len(opened), 1)
        self.assertIn("-a Terminal", opened[0])
        self.assertIn("setup everything agreed", self.get("home/.avgen-install/AV Gen setup.command"))
        rc, text = self.person([("Which assistant", "4"), ("Install Blender", "no"),
                                ("Houdini", "no"), ("BlackHole", "no"), ("Adobe", "no"), ("Open AV Gen now", "no")],
                               "setup", "everything", "agreed")
        self.assertEqual(rc, 0, text)
        self.assertIn("AV Gen Installer has put the app in place", text)
        self.assertNotIn("build AV Gen from its code", text)
        self.assertEqual(self.downloads(), [])

    def test_everything_without_a_terminal_leaves_the_app_and_a_note(self):
        self.put("no-terminal", "")
        self.once("from-package", "app")
        self.once("from-package", "everything", "agreed")
        self.assertTrue(self.installed())
        self.assertIn("avgen setup", self.calls("osascript")[0])

    def test_without_the_agreement_the_terms_are_asked(self):
        asked, _, _ = self.agent({}, "setup", "everything", "--set", "assistant=none")
        self.assertEqual(asked, ["accept_prerelease"])

    def test_blackhole_opens_the_very_file_that_was_checked(self):
        rc, text = self.once("from-package", "blackhole")
        self.assertEqual(rc, 0, text)
        opened = self.calls("open")[0][len("open "):]
        self.assertEqual(self.calls("pkgutil"), ["pkgutil --check-signature " + opened])
        with open(opened) as f:
            self.assertEqual(f.read(), "the maker's package")
        self.assertEqual(os.stat(os.path.dirname(opened)).st_mode & 0o777, 0o700)
        self.assertTrue(os.path.exists(self.p("home/.avgen-install/installed/blackhole")))

    def test_blackhole_that_cannot_be_had_is_said_in_a_window(self):
        self.put("offline", "")
        self.once("from-package", "blackhole")
        self.assertEqual(self.calls("open"), [])
        self.assertEqual(len(self.calls("osascript")), 1)
        self.assertFalse(os.path.exists(self.p("home/.avgen-install/installed/blackhole")))
        self.assertTrue(self.installed())


class LicencePage(unittest.TestCase):
    def test_the_page_shows_every_word_of_the_licence(self):
        page = subprocess.run(["/usr/bin/env", "python3", os.path.join(ROOT, "tools/ci/pkg/licence_page.py"),
                               os.path.join(ROOT, "LICENSE")], capture_output=True, check=True).stdout.decode("utf-8")
        with open(os.path.join(ROOT, "LICENSE"), encoding="utf-8") as f:
            text = f.read()
        words = lambda t: re.findall(r"[^\W_]+", t)
        shown = html.unescape(re.sub(r"</?(p|b|h2|ol|ul|li|hr)>", " ", page))
        self.assertEqual(words(shown), words(re.sub(r"(?m)^\d+\. ", "", text)))
        self.assertNotIn("<", shown)
        self.assertNotIn("**", shown)


class Assistant(Bench):
    """The assistant is a choice of its own on both paths. One that was not picked is not mentioned, looked for or installed."""

    def test_claude_with_av_gen_only(self):
        self.fake_agy("home/.local/bin/agy", "1.6.5")
        answers = dict(self.ONLY, assistant="claude", accept_claude="yes")
        asked, rc, text = self.agent(answers)
        self.assertEqual((asked, rc), (["setup", "assistant", "accept_prerelease", "accept_claude", "blackhole"], 0), text)
        self.assertTrue(os.path.exists(self.p("home/.local/bin/claude")))
        self.assertIn("choose Assistant, add an account", text)
        self.assertEqual(self.calls("agy"), [])
        # Gemini is named once, as the other choice, and never again after Claude is picked.
        self.assertNotRegex(text.split("@@ASK accept_prerelease")[1], "Gemini|Google|Antigravity")

    def test_no_to_the_risks_means_no_assistant(self):
        asked, rc, _ = self.agent(dict(self.ONLY, assistant="claude", accept_claude="no"))
        self.assertEqual((asked[-1], rc), ("blackhole", 0))
        self.assertFalse(os.path.exists(self.p("home/.local/bin/claude")))
        self.assertEqual(self.get("home/.avgen-install/assistant").strip(), "none")

    def test_gemini_is_offered_and_nothing_is_picked_for_the_person(self):
        asked, rc, text = self.agent({}, "--set", "setup=only")
        self.assertEqual((asked, rc), (["assistant"], 10))
        self.assertIn("answers: claude | gemini | both | none", text)
        self.assertRegex(text, "Gemini.*from Google. It needs a Google account")
        self.assertRegex(text, "Claude.*from Anthropic")

    def test_nothing_is_called_new(self):
        texts = [SCRIPT, os.path.join(ROOT, "docs/install.md")]
        for where, _, names in os.walk(os.path.join(ROOT, "tools/ci/pkg")):
            texts += [os.path.join(where, n) for n in names if not n.startswith(".")]
        self.assertGreaterEqual(len(texts), 8)
        for name in texts:
            with open(name, encoding="utf-8", errors="replace") as f:
                self.assertNotRegex(f.read(), r"(?i)new in AV Gen|\(new\)", name)

    def test_gemini_can_be_left_out(self):
        self.put("install.sh", self.get("install.sh").replace("\nOFFER_GEMINI=1 ", "\nOFFER_GEMINI=0 "))
        asked, rc, text = self.agent({}, "--set", "setup=only", "--set", "assistant=gemini")
        self.assertEqual((asked, rc), (["assistant"], 10))
        self.assertIn("answers: claude | none", text)
        self.assertNotIn("Gemini", text)
        self.assertEqual(self.once("assistant", "gemini")[0], 1)

    def test_changing_it_later_touches_nothing_else(self):
        self.agent(self.ONLY)
        asked, rc, text = self.agent({"assistant": "claude", "accept_claude": "yes"}, "assistant")
        self.assertEqual((asked, rc), (["assistant", "accept_claude"], 0), text)
        self.assertEqual(self.get("home/.avgen-install/assistant").strip(), "claude")
        self.assertEqual(len(self.downloads()), 1)
        asked, rc, _ = self.agent({"assistant": "none"}, "assistant")
        self.assertEqual((asked, rc), (["assistant"], 0))
        self.assertEqual(self.get("home/.avgen-install/assistant").strip(), "none")


class Gemini(Bench):

    def no_secret(self, text):
        self.assertNotIn(SECRET, text)
        for where, _, names in os.walk(self.p("home")):
            for n in names:
                with open(os.path.join(where, n), "rb") as f:
                    self.assertTrue(n in ("agy", "claude") or SECRET.encode() not in f.read(), n)
        self.assertFalse([c for c in self.calls("agy") if c not in ("agy --version", "agy login --status", self.FIRST)])

    FIRST = "agy --no-server --output-format json -p /config"

    def test_agy_sets_itself_up_once(self):
        """AV Gen runs agy where it can't write its first files. So it is started once here, signed in and agreed to."""
        answers = dict(self.ONLY, assistant="gemini", accept_gemini="yes", gemini_login="yes")
        self.agent(answers)  # signed out: not yet
        self.assertEqual(self.calls("agy").count(self.FIRST), 0)
        self.put("google-signed-in", "")
        _, rc, text = self.agent(answers)
        self.assertEqual(rc, 0, text)
        self.assertEqual(self.calls("agy").count(self.FIRST), 1)
        where, *rest = self.get("first-run").strip().split("\n")
        self.assertEqual(rest, ["update off: 1"])  # and nothing in the folder
        self.assertFalse(os.path.exists(where))
        self.no_secret(text)
        _, rc, text = self.agent({}, "assistant")
        self.agent(dict(answers), "assistant")
        self.assertEqual(self.calls("agy").count(self.FIRST), 1)

    def test_agy_that_cannot_set_itself_up_is_said(self):
        self.put("google-signed-in", "")
        s = self.get("install.sh")
        self.assertIn("\nAGY_FIRST_RUN_LIMIT=30 ", s)
        self.put("install.sh", s.replace("\nAGY_FIRST_RUN_LIMIT=30 ", "\nAGY_FIRST_RUN_LIMIT=1 "))
        for how in ("first-run-fails", "first-run-hangs"):
            self.put(how, "")
            _, rc, text = self.agent(dict(self.ONLY, assistant="gemini", accept_gemini="yes"), *(("assistant",) if how.endswith("hangs") else ()))
            self.assertEqual(rc, 0, text)
            self.assertIn("could not set itself up. Run agy once in Terminal", text)
            self.no_secret(text)
            os.remove(self.p(how))

    def test_an_agy_that_is_not_googles_is_never_started(self):
        """Not for its version either, on every way that looks at it; and it is the person's to delete."""
        self.put("google-signed-in", "")
        self.fake_agy("home/.local/bin/agy", "1.6.5")
        before = self.get("home/.local/bin/agy")
        self.put("agy-here-team", "AAAAAAAAAA\n")
        answers = dict(self.ONLY, assistant="gemini", accept_gemini="yes", gemini_login="yes")
        ways = [("install", answers, (), "it is not used"), ("later", answers, ("assistant",), "it is not used"),
                ("list", {}, (), "the one here is not signed by Google"), ("add", dict(answers, add="gemini"), (), "it is not used")]
        for name, given, cmd, said in ways:
            with self.subTest(name):
                asked, rc, text = self.agent(given, *cmd)
                self.assertIn(said, text)
                self.assertNotIn("gemini_login", asked)
                self.assertEqual(self.calls("agy"), [])
                self.assertEqual(self.get("home/.local/bin/agy"), before)

    def test_gemini_only_never_mentions_claude(self):
        self.program("home/.local/bin/claude", 'echo "claude $*" >> "$BENCH/calls"')
        self.put("google-signed-in", "")
        for setup, base in (("only", self.ONLY), ("everything", self.ALL)):
            asked, rc, text = self.agent(dict(base, assistant="gemini", accept_gemini="yes"), "--set", "setup=" + setup)
            self.assertEqual(rc, 0, text)
            self.assertNotIn("accept_claude", asked)
            self.assertNotIn("Claude Code", text.split("@@STEP Checking the result")[-1])
            self.assertEqual(self.calls("claude"), [])
            self.no_secret(text)
        self.assertTrue(os.access(self.p("home/.local/bin/agy"), os.X_OK))
        self.assertFalse(os.path.exists(self.p("home/.zshrc")))

    def test_no_agreement_no_install(self):
        """What goes to Google is said first. Until the person says yes, nothing of Google's is fetched or started."""
        ways = [("only", self.ONLY, ()), ("everything", self.ALL, ()), ("later", {}, ("assistant",)), ("list", {"add": "gemini"}, ())]
        for name, base, cmd in ways:
            if name == "everything":  # a Mac without AV Gen again
                shutil.rmtree(self.p("home/.avgen-install"))
                shutil.rmtree(self.app())
            extra = ("--set", "setup=" + name) if name in ("only", "everything") else ()
            answers = dict(base, assistant="gemini")
            asked, rc, text = self.agent(answers, *cmd, *extra)
            self.assertEqual((asked[-1], rc), ("accept_gemini", 10), text)
            before = text.split("@@ASK accept_gemini")[0]
            for said in ("are sent to Google", "antigravity.google/terms", "It works through Antigravity CLI", "staff and contractors may view it", "Google keeps this until you ask it to delete it", "Enable Telemetry", "anything confidential",
                         "Passwords, keys and sign-in folders stay closed", "scripts in Blender and Houdini", "read public web pages"):
                self.assertIn(said, before)
            self.assertIn("@@ASK accept_gemini (accept)", text)
            self.assertNotIn("suggested", text.split("@@ASK accept_gemini")[1])
            asked, rc, text = self.agent(dict(answers, accept_gemini="no"), *cmd)
            self.assertEqual(rc, 0, text)
            self.assertFalse(os.path.exists(self.p("home/.local/bin/agy")))
            self.assertEqual([c for c in self.calls("curl") if "agy" in c or "antigravity" in c], [])
            self.assertEqual(self.get("home/.avgen-install/assistant").strip(), "none")

    def test_the_person_signs_in_themselves(self):
        _, rc, text = self.agent(dict(self.ONLY, assistant="gemini", accept_gemini="yes", gemini_login="yes"))
        self.assertEqual(rc, 11, text)
        self.assertIn('agy" login', text)
        self.no_secret(text)

    def test_one_that_is_here_and_signed_out_is_kept(self):
        """On both paths: nothing is downloaded again, and the sign-in is the person's own, in their Terminal."""
        self.fake_agy("home/.local/bin/agy", "1.6.5")
        before = self.get("home/.local/bin/agy")
        for setup, base in (("only", self.ONLY), ("everything", self.ALL)):
            answers = dict(base, assistant="gemini", accept_gemini="yes", gemini_login="yes")
            _, rc, text = self.agent(answers, "--set", "setup=" + setup)
            self.assertEqual(rc, 11, text)
            self.assertIn("/.local/bin/agy\" login", text)
            self.assertEqual([c for c in self.calls("curl") if "agy" in c or "antigravity" in c], [])
            self.assertEqual(self.get("home/.local/bin/agy"), before)
            self.put("google-signed-in", "")  # they have
            _, rc, text = self.agent(answers, "--set", "setup=" + setup)
            self.assertEqual(rc, 0, text)
            self.assertNotIn("@@PERSON", text)
            if setup == "only":  # an assistant is not told of finished steps when questions follow
                self.assertIn("Signed in to Google", text)
            os.remove(self.p("google-signed-in"))
            self.no_secret(text)

    def test_both_are_agreed_to_one_by_one(self):
        self.put("google-signed-in", "")
        asked, rc, text = self.agent(dict(self.ONLY, assistant="both", accept_claude="yes", accept_gemini="no"))
        self.assertEqual(rc, 0, text)
        self.assertEqual(asked[3:5], ["accept_claude", "accept_gemini"])
        self.assertEqual(self.get("home/.avgen-install/assistant").strip(), "claude")

    def test_an_old_one_is_replaced_and_a_wrong_one_refused(self):
        self.put("google-signed-in", "")
        self.fake_agy("home/.local/bin/agy", "1.5.0")
        self.put("agy-team", "AAAAAAAAAA\n")
        _, rc, text = self.agent(dict(self.ONLY, assistant="gemini", accept_gemini="yes"))
        self.assertIn("not signed by Google", text)
        self.assertIn("1.5.0", self.get("home/.local/bin/agy"))
        self.put("agy-team", "EQHXZ8M8AV\n")
        _, rc, text = self.agent({"add": "gemini"})
        self.assertEqual(rc, 0, text)
        self.assertIn("1.6.5", self.get("home/.local/bin/agy"))

    def test_uninstall_knows_it(self):
        self.put("google-signed-in", "")
        self.agent(dict(self.ONLY, assistant="gemini", accept_gemini="yes"))
        _, rc, text = self.agent({"remove": "gemini", "remove_sure": "yes"}, "uninstall")
        self.assertEqual(rc, 0, text)
        self.assertFalse(os.path.exists(self.p("home/.local/bin/agy")))
        self.assertTrue(self.installed())


class Adding(Bench):
    """AV Gen is here: the installer shows what there is, and adds only what is ticked."""

    def setUp(self):
        super().setUp()
        self.agent(self.ONLY)
        self.put("calls", "")
        os.utime(self.app() + "/Contents/MacOS/avgen", (1000, 1000))

    def untouched(self):
        self.assertEqual(self.downloads(), [])
        self.assertEqual(os.stat(self.app() + "/Contents/MacOS/avgen").st_mtime, 1000)

    def ids(self, text):
        return re.findall(r"^  \[.\] ([\w-]+):", text, re.M)

    def test_the_list(self):
        asked, rc, text = self.agent({})
        self.assertEqual((asked, rc), (["add"], 10), text)
        self.assertEqual(self.ids(text), ["claude", "gemini", "blender", "houdini", "blackhole", "adobe", "again"])
        self.assertIn("AV Gen 0.0.9 (aaaaaaaaa)", text)
        asked, rc, text = self.agent({"add": "none"})
        self.assertEqual((asked, rc), (["add"], 0), text)
        self.untouched()

    def test_only_blackhole(self):
        _, rc, text = self.agent({"add": "blackhole"})
        self.assertEqual(rc, 11, text)
        self.assertIn("@@PERSON blackhole", text)
        os.makedirs(self.p("HAL/BlackHole2ch.driver"))
        asked, rc, text = self.agent({})
        self.assertEqual((asked, rc), ([], 0), text)
        self.assertIn("Multi-Output", text)
        self.assertNotRegex(text, "Blender|Houdini|Adobe")
        self.untouched()

    def test_only_blender(self):
        self.tools_for_blender()
        asked, rc, text = self.agent({"add": "blender", "blender_open": "no"})
        self.assertEqual((asked, rc), (["add", "blender_open"], 0), text)
        self.assertTrue(os.path.exists(self.p("Applications/Blender.app")))
        self.assertTrue(os.path.exists(self.p("home/.local/bin/blender-mcp")))
        self.assertNotRegex(text.split("@@ASK blender_open")[1], "Houdini|Adobe|BlackHole")
        self.untouched()
        _, _, text = self.agent({})
        self.assertNotIn("blender", self.ids(text))

    def test_blender_without_its_connection_needs_attention(self):
        os.makedirs(self.p("Applications/Blender.app"))
        _, _, text = self.agent({})
        self.assertIn("needs attention", text)
        self.assertIn("blender", self.ids(text))

    def everything_there(self):
        for sub in ("Applications/Blender.app", "HAL/BlackHole2ch.driver", "Applications/Adobe Substance 3D Painter.app"):
            os.makedirs(self.p(sub))
        self.put("audio", "BlackHole 2ch\n")
        self.program("Applications/Houdini/Current/Frameworks/Houdini.framework/Versions/Current/Resources/bin/hython", "")
        self.program("home/.local/bin/claude", "echo 2.1.400")
        self.fake_agy("home/.local/bin/agy", "1.6.5")
        self.put("google-signed-in", "")
        self.put("home/.local/bin/blender-mcp", "#!/x/python\n")

    def test_nothing_missing(self):
        self.everything_there()
        asked, rc, text = self.agent({})
        self.assertEqual(asked, ["add"])
        self.assertIn("Nothing is missing", text)
        self.assertEqual(self.ids(text), ["again"])

    def test_the_update_only_when_ticked(self):
        self.release = B
        asked, rc, text = self.agent({"add": "none"})
        self.assertIn("update", self.ids(text))
        self.untouched()
        _, rc, text = self.agent({"add": "update"})
        self.assertEqual(rc, 0, text)
        self.assertIn(B[:12], self.get("Applications/AV Gen.app/Contents/Resources/VERSION.json"))

    def test_everything_again(self):
        asked, _, _ = self.agent(dict(self.ONLY, add="again"))
        self.assertEqual(asked, ["add", "setup", "assistant", "accept_prerelease", "blackhole"])

    def test_offline_and_from_the_package(self):
        self.put("offline", "")
        self.release = "nowhere"
        self.once("from-package", "add")
        self.assertIn("setup add", self.get("home/.avgen-install/AV Gen setup.command"))
        asked, _, text = self.agent({"add": "none"})
        self.assertEqual(asked, ["add"])
        self.assertIn("could not be looked up", text)

    def test_a_person_ticks_blackhole(self):
        rc, text = self.person([("Type numbers", "5"), ("Type numbers", "")])
        self.assertEqual(rc, 0, text)
        self.assertEqual(len(self.calls("sudo")), 1)
        self.untouched()

    def test_a_rehearsal_of_it(self):
        """It said yes to BlackHole and never ended: a step for the person's own hands is only told in a rehearsal."""
        asked, rc, text = self.agent({"add": "blender,blackhole", "blender_open": "no"}, "--rehearse", "setup", "add")
        self.assertEqual((asked, rc), (["add", "blender_open"], 0), text)
        self.untouched()


if __name__ == "__main__":
    unittest.main()
