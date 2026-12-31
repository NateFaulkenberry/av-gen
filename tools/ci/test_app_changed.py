#!/usr/bin/env python3
"""tools/ci/app-changed.sh and its list, tools/ci/not-in-app.txt (ADR-3416).

    python3 tools/ci/test_app_changed.py"""
import os, re, shutil, subprocess, tempfile, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def names():
    with open(ROOT + "/tools/ci/not-in-app.txt") as f:
        return [line.strip() for line in f if line.strip() and not line.startswith("#")]


class List(unittest.TestCase):
    def test_it_names_nothing_the_app_is_made_of(self):
        with open(ROOT + "/tools/package_app.sh") as f:
            layout = re.findall(r'src="([^"$]+)', f.read())
        self.assertGreater(len(layout), 8)
        made_of = layout + ["src/", "cmake/", "CMakeLists.txt", "CMakePresets.json", "tools/package_app.sh", "assets/", "CREDITS.md", "docs/dependencies.md"]
        for name in names():
            for part in made_of:
                self.assertFalse(part.startswith(name) or (part.endswith("/") and name.startswith(part)), "%s holds %s" % (name, part))

    def test_every_name_is_there(self):
        tracked = subprocess.run(["git", "-C", ROOT, "ls-files"], stdout=subprocess.PIPE, text=True, check=True).stdout.split("\n")
        for name in names():
            self.assertTrue(any(t == name or (name.endswith("/") and t.startswith(name)) for t in tracked), name)


class Changed(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = tmp.name
        self.env = dict(os.environ, GIT_CONFIG_GLOBAL="/dev/null", GIT_CONFIG_NOSYSTEM="1", GIT_AUTHOR_NAME="t", GIT_AUTHOR_EMAIL="t@example.com",
                        GIT_COMMITTER_NAME="t", GIT_COMMITTER_EMAIL="t@example.com", GITHUB_REPOSITORY="o/r",
                        PATH=self.tmp + "/bin:" + os.environ["PATH"])
        os.makedirs(self.tmp + "/bin")
        self.releases()
        self.repo = self.tmp + "/repo"
        os.makedirs(self.repo + "/tools/ci")
        for name in ("app-changed.sh", "not-in-app.txt"):
            shutil.copy(ROOT + "/tools/ci/" + name, self.repo + "/tools/ci/" + name)
        self.git("init", "-q", "-b", "main")
        self.git("remote", "add", "origin", self.repo)
        self.commit("src/a.cpp")

    def git(self, *args):
        subprocess.run(["git", *args], cwd=self.repo, env=self.env, check=True)

    def commit(self, *files):
        for name in files:
            os.makedirs(os.path.dirname(os.path.join(self.repo, name)) or self.repo, exist_ok=True)
            with open(os.path.join(self.repo, name), "a") as f:
                f.write("x\n")
        self.git("add", "-A")
        self.git("commit", "-q", "-m", "work")

    def publish(self, *versions):
        self.git("tag", "v" + versions[-1])
        self.releases(*versions)

    def releases(self, *versions, rc=0):
        with open(self.tmp + "/bin/gh", "w") as f:
            f.write("#!/bin/bash\n" + "".join("echo v%s\n" % v for v in versions) + "exit %d\n" % rc)
        os.chmod(self.tmp + "/bin/gh", 0o755)

    def app(self):
        out = self.tmp + "/output"
        open(out, "w").close()
        subprocess.run(["tools/ci/app-changed.sh"], cwd=self.repo, env=dict(self.env, GITHUB_OUTPUT=out), check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        with open(out) as f:
            return f.read().strip()

    def test_the_answers(self):
        self.assertEqual(self.app(), "app=true")  # nothing published yet
        self.publish("0.3.9")
        self.commit("tests/t.cpp", "docs/decisions/ADR.md", "tools/ci/x.sh", ".github/workflows/ci.yml")
        self.assertEqual(self.app(), "app=false")
        self.commit("docs/help/start.md")
        self.assertEqual(self.app(), "app=true")
        self.commit("tests/u.cpp")  # the last push alone is not what counts
        self.assertEqual(self.app(), "app=true")
        self.publish("0.3.9", "0.3.10")
        self.assertEqual(self.app(), "app=false")
        self.git("mv", "src/a.cpp", "tests/a.cpp")
        self.git("commit", "-q", "-m", "moved out")
        self.assertEqual(self.app(), "app=true")

    def test_a_bad_version_and_its_repair(self):
        self.publish("0.3.9")
        self.commit("src/a.cpp")
        self.publish("0.3.10", "0.3.9", "0.3.10")
        self.git("revert", "--no-edit", "HEAD")
        self.assertEqual(self.app(), "app=true")  # as 0.3.9 was, but 0.3.10 is what people have

    def test_in_doubt_it_goes_out(self):
        self.publish("0.3.9")
        self.releases("0.3.9", rc=1)
        self.assertEqual(self.app(), "app=true")
        self.releases("0.3.11")  # no such tag
        self.assertEqual(self.app(), "app=true")


if __name__ == "__main__":
    unittest.main()
