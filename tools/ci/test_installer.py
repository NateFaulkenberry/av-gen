#!/usr/bin/env python3
"""Checks install.sh: both choices, moving from one to the other, updating, removing, and what it says when it cannot go on.

    python3 tools/ci/test_installer.py [-v] [TestCase.test_name]

Nothing is installed on this Mac. Each check gets a folder of its own with a home, an Applications folder, a small
stand-in app and stand-ins for every program that would reach the network, a password or another tool. They write down
that they were called. install.sh runs from a copy whose fixed places (/Applications, /opt/homebrew, the Trash) point into
that folder, inside a sandbox that cannot write anywhere else.
"""
import hashlib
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
OTHER_TOOLS = ("brew", "claude", "git", "gh", "xcode-select", "xcrun", "uv", "blender-mcp")

STUB_C = """
#include <stdio.h>
#include <string.h>
int main(int argc, char** argv) {
    if (argc > 1 && !strcmp(argv[1], "--check-install")) { puts("{}"); return BAD; }
    puts("avgen 0.0.1");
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
    subprocess.run(["cc", "-DBAD=%d" % bad, source, "-o", app + "/Contents/MacOS/avgen"], check=True)
    os.remove(source)
    with open(app + "/Contents/Info.plist", "w") as f:
        f.write('<?xml version="1.0"?><plist version="1.0"><dict><key>CFBundleIdentifier</key><string>com.avgen.avgen</string>'
                "<key>CFBundleExecutable</key><string>avgen</string><key>CFBundlePackageType</key><string>APPL</string>"
                "<key>CFBundleShortVersionString</key><string>0.0.1</string><key>CFBundleVersion</key><string>0.0.1</string>"
                "</dict></plist>")
    with open(app + "/Contents/Resources/VERSION.json", "w") as f:
        json.dump({"engine": "0.0.1", "revision": commit[:12]}, f)
    shutil.copy(SCRIPT, app + "/Contents/Resources/install.sh")
    subprocess.run(["codesign", "--force", "--sign", "-", app], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return app


class Bench(unittest.TestCase):
    maxDiff = None

    @classmethod
    def setUpClass(cls):
        cls.shared = os.path.realpath(tempfile.mkdtemp(prefix="avgen-installer-"))
        for commit, bad in ((A, 0), (B, 0), (BAD, 1)):
            rel = os.path.join(cls.shared, commit[0])
            work = rel + "-app"
            os.makedirs(rel)
            os.makedirs(work)
            make_app(work, commit, bad)
            name = "AV-Gen-20261229-%s-arm64.zip" % commit[:9]
            subprocess.run(["ditto", "-c", "-k", "--keepParent", "AV Gen.app", os.path.join(rel, name)], cwd=work, check=True)
            with open(os.path.join(rel, name), "rb") as f:
                data = f.read()
            with open(rel + "/preview.json", "w") as f:
                json.dump({"version": "0.0.1", "commit": commit, "date": "29 Dec 2026", "file": name, "size": len(data),
                           "sha256": hashlib.sha256(data).hexdigest(), "minMacOS": "26.0", "teamId": ""}, f)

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
        for name in OTHER_TOOLS:
            self.program("bin/" + name, 'echo "%s $*" >> "$BENCH/calls"; exit 1' % name)
        self.put("os", "26.2\n")
        self.put("memory", "68719476736\n")
        self.put("free", "500000000\n")
        self.put("calls", "")
        self.put("signature", SIGNED)
        self.put("signature-rc", "0\n")
        self.blackhole(b"the maker's package")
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
        self.put("install.sh", text)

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

    def argv(self, args):
        profile = ('(version 1)(allow default)(deny file-write* (subpath "/"))(allow file-write* (subpath "%s")(subpath "/dev"))'
                   "(deny network*)" % self.d)
        return ["sandbox-exec", "-p", profile, "/bin/bash", self.p("install.sh")] + list(args)

    def env(self):
        return {"HOME": self.p("home"), "PATH": self.p("bin") + ":/usr/bin:/bin:/usr/sbin:/sbin", "TMPDIR": self.p("tmp"),
                "BENCH": self.d, "LANG": "en_US.UTF-8", "AVGEN_NO_PICTURE": "1", "TERM": "xterm-256color",
                "AVGEN_RELEASE_URL": "file://" + os.path.join(self.shared, self.release[0])}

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

    ONLY = {"setup": "only", "accept_prerelease": "yes", "blackhole": "no"}
    ALL = {"setup": "everything", "accept_prerelease": "yes", "build_self": "no", "accept_claude": "no", "app_blender": "no",
           "app_houdini": "no", "blackhole": "no", "adobe_page": "no"}


class Only(Bench):
    def test_asks_three_things_and_touches_no_other_tool(self):
        asked, rc, text = self.agent(self.ONLY)
        self.assertEqual((asked, rc), (["setup", "accept_prerelease", "blackhole"], 0), text)
        self.assertTrue(self.installed())
        self.assertIn("@@DONE", text)
        self.assertIn("needs Claude Code", text)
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
        self.assertEqual((asked, rc), (["setup", "accept_prerelease"], 0), text)
        self.assertIn("Multi-Output", text)

    def test_a_damaged_or_wrongly_signed_blackhole_is_refused(self):
        self.blackhole(b"something else", sha="0" * 64)
        _, _, text = self.agent(dict(self.ONLY, blackhole="yes"))
        self.assertIn("checksum is wrong", text)
        self.assertNotIn("sudo installer", text)
        self.blackhole(b"something else")
        self.put("signature", SIGNED.replace("Q5C99V536K", "AAAAAAAAAA"))
        _, _, text = self.agent(dict(self.ONLY, blackhole="yes"))
        self.assertIn("not signed by its maker", text)
        self.assertNotIn("sudo installer", text)

    def test_running_it_again_asks_and_downloads_nothing(self):
        self.agent(self.ONLY)
        asked, rc, text = self.agent({})
        self.assertEqual((asked, rc), ([], 0), text)
        self.assertEqual(len(self.downloads()), 1)

    def test_little_space_is_enough(self):
        self.put("free", "9000000\n")
        asked, rc, _ = self.agent(self.ONLY)
        self.assertEqual((asked, rc), (["setup", "accept_prerelease", "blackhole"], 0))

    def test_a_copy_built_earlier_stays_and_the_ready_app_is_used(self):
        self.put("home/.avgen-install/way", "build\n")
        self.put("home/.avgen-install/answers/build_self", "yes")
        asked, rc, text = self.agent(self.ONLY)
        self.assertEqual(rc, 0, text)
        self.assertNotIn("build_self", asked)
        self.assertTrue(self.installed())
        self.assert_no_other_tools()

    def test_a_person_in_terminal(self):
        rc, text = self.person([("1 or 2", "3"), ("1 or 2", "1"), ("continue", "yes"), ("BlackHole 2ch", "no"), ("Open AV Gen now", "no")])
        self.assertEqual(rc, 0, text)
        self.assertLess(text.index("Checking your Mac"), text.index("What to install"))
        self.assertLess(text.index("What to install"), text.index("pre-release software"))
        self.assertIn("5/5", text)
        self.assertTrue(self.installed())
        self.assert_no_other_tools(text.split("Before we start")[1])
        # Return now means what was chosen before.
        rc, text = self.person([("1 or 2", ""), ("continue", "yes"), ("BlackHole 2ch", ""), ("Open AV Gen now", "no")])
        self.assertEqual(rc, 0, text)
        self.assertEqual(self.get("home/.avgen-install/setup").strip(), "only")


class Everything(Bench):
    def test_asks_what_it_always_asked(self):
        asked, rc, text = self.agent(self.ALL)
        self.assertEqual((asked, rc), (["setup", "accept_prerelease", "build_self", "accept_claude", "app_blender", "app_houdini",
                                        "blackhole", "adobe_page"], 0), text)
        self.assertTrue(self.installed())

    def test_from_only_to_everything_keeps_what_is_there(self):
        self.agent(self.ONLY)
        os.utime(self.app() + "/Contents/MacOS/avgen", (1000, 1000))
        asked, rc, text = self.agent(self.ALL, "--set", "setup=everything")
        self.assertEqual((asked, rc), (["build_self", "accept_claude", "app_blender", "app_houdini", "adobe_page"], 0), text)
        self.assertEqual(len(self.downloads()), 1)
        self.assertEqual(os.stat(self.app() + "/Contents/MacOS/avgen").st_mtime, 1000)
        self.assertEqual(self.get("home/.avgen-install/setup").strip(), "everything")

    def test_somebody_from_before_the_choice_gets_everything_suggested(self):
        self.put("home/.avgen-install/way", "app\n")
        asked, _, text = self.agent({})
        self.assertEqual(asked, ["setup"])
        self.assertIn("suggested: everything", text)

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
            asked, rc, text = self.agent({"accept_prerelease": "no"}, "--set", "setup=" + setup)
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
            self.assertEqual(asked, ["setup", "accept_prerelease", "blackhole"] if setup == "only" else
                             ["setup", "accept_prerelease", "build_self", "accept_claude", "app_blender", "app_houdini",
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
        rc, text = self.person([("build AV Gen from its code", "no"), ("Do you accept", "no"), ("Install Blender", "no"),
                                ("Houdini", "no"), ("BlackHole", "no"), ("Adobe", "no"), ("Open AV Gen now", "no")],
                               "setup", "everything", "agreed")
        self.assertEqual(rc, 0, text)
        self.assertEqual(self.downloads(), [])

    def test_everything_without_a_terminal_leaves_the_app_and_a_note(self):
        self.put("no-terminal", "")
        self.once("from-package", "app")
        self.once("from-package", "everything", "agreed")
        self.assertTrue(self.installed())
        self.assertIn("avgen setup", self.calls("osascript")[0])

    def test_without_the_agreement_the_terms_are_asked(self):
        asked, _, _ = self.agent({}, "setup", "everything")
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


if __name__ == "__main__":
    unittest.main()
