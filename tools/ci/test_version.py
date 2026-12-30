#!/usr/bin/env python3
"""The version number cmake/GitRevision.cmake gives a build (ADR-3415), in repositories made for the purpose.

    python3 tools/ci/test_version.py

Needs git and cmake; touches nothing outside a temporary folder."""
import os, re, shutil, subprocess, tempfile, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
LINE = "src/api/engine_version.hpp"


class Version(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = os.path.realpath(tmp.name)
        self.env = dict(os.environ, GIT_CONFIG_GLOBAL="/dev/null", GIT_CONFIG_NOSYSTEM="1", GIT_CEILING_DIRECTORIES=self.tmp,
                        GIT_AUTHOR_NAME="t", GIT_AUTHOR_EMAIL="t@example.com", GIT_COMMITTER_NAME="t", GIT_COMMITTER_EMAIL="t@example.com")
        self.repo = os.path.join(self.tmp, "repo")
        os.makedirs(os.path.join(self.repo, "src/api"))
        self.git("init", "-q", "-b", "main")
        self.commit("before the number")
        self.number("0.3")

    def git(self, *args, cwd=None):
        r = subprocess.run(["git", *args], cwd=cwd or self.repo, env=self.env, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.assertEqual(r.returncode, 0, r.stdout)
        return r.stdout.strip()

    def commit(self, name):
        with open(os.path.join(self.repo, "file-" + re.sub(r"\W", "-", name)), "w") as f:
            f.write(name)
        self.git("add", "-A")
        self.git("commit", "-q", "-m", name)

    def number(self, value):
        with open(os.path.join(self.repo, LINE), "w") as f:
            f.write('inline constexpr const char* kEngineMajorMinor = "%s";\n' % value)
        self.commit("version " + value)

    def push(self):
        self.git("update-ref", "refs/remotes/origin/main", "main")

    def version(self, where=None):
        out = os.path.join(self.tmp, "out.hpp")
        subprocess.run(["cmake", "-DSOURCE_DIR=" + (where or self.repo), "-DTEMPLATE=" + ROOT + "/cmake/build_info.hpp.in",
                        "-DOUT=" + out, "-DAVGEN_BUILD_TYPE=Release", "-P", ROOT + "/cmake/GitRevision.cmake"], env=self.env, check=True)
        with open(out) as f:
            return re.search(r'AVGEN_VERSION "(.*)"', f.read()).group(1)

    def test_it_counts_the_commits_since_the_number_changed(self):
        self.push()
        self.assertEqual(self.version(), "0.3.0")
        for i in range(12):
            self.commit("work %d" % i)
        self.push()
        self.assertEqual(self.version(), "0.3.12")
        self.number("0.4")
        self.push()
        self.assertEqual(self.version(), "0.4.0")
        self.commit("more")
        self.push()
        self.assertEqual(self.version(), "0.4.1")

    def test_it_rises_whichever_way_round_a_merge_is(self):
        # main merged into a branch, then main moved to it: main's own line of commits gets SHORTER.
        self.git("checkout", "-q", "-b", "side")
        self.commit("side")
        self.git("checkout", "-q", "main")
        for i in range(5):
            self.commit("main %d" % i)
        self.push()
        self.assertEqual(self.version(), "0.3.5")
        self.git("checkout", "-q", "side")
        self.git("merge", "-q", "--no-ff", "-m", "main into side", "main")
        self.git("branch", "-f", "main", "side")
        self.push()
        self.assertEqual(self.git("rev-list", "--count", "--first-parent", "HEAD"), "4")
        self.assertEqual(self.version(), "0.3.7")

    def test_a_branch_from_before_the_number_does_not_change_it(self):
        self.git("checkout", "-q", "-b", "old", "main~1")
        self.commit("old work")
        self.git("checkout", "-q", "main")
        self.commit("new work")
        self.git("merge", "-q", "--no-ff", "-m", "old into main", "old")
        self.push()
        self.assertEqual(self.version(), "0.3.3")

    def test_a_copy_of_its_own_says_local(self):
        self.push()
        self.commit("not pushed")
        self.assertEqual(self.version(), "0.3.1+local")
        self.push()
        self.assertEqual(self.version(), "0.3.1")
        with open(os.path.join(self.repo, "scratch"), "w") as f:
            f.write("an untracked file changes nothing")
        self.assertEqual(self.version(), "0.3.1")
        with open(os.path.join(self.repo, "file-not-pushed"), "a") as f:
            f.write("changed")
        self.assertEqual(self.version(), "0.3.1+local")

    def test_an_older_commit_of_main_keeps_its_number(self):
        for i in range(3):
            self.commit("work %d" % i)
        self.push()
        self.git("checkout", "-q", "main~2")
        self.assertEqual(self.version(), "0.3.1")

    def test_clones(self):
        for i in range(4):
            self.commit("work %d" % i)
        self.git("config", "uploadpack.allowFilter", "true")
        url = "file://" + self.repo
        for name, options, expected in (("whole", [], "0.3.4"), ("no-old-contents", ["--filter=blob:none"], "0.3.4"),
                                        ("shallow", ["--depth", "1"], "0.3.0+shallow")):
            where = os.path.join(self.tmp, name)
            self.git("clone", "-q", *options, url, where, cwd=self.tmp)
            # What is missing must not be fetched for it: a build works offline.
            self.git("remote", "set-url", "origin", "file:///nowhere", cwd=where)
            self.assertEqual(self.version(where), expected, name)

    def test_no_git(self):
        shutil.rmtree(os.path.join(self.repo, ".git"))
        self.assertEqual(self.version(), "0.3.0+nogit")

    def test_the_repositorys_own_file_holds_the_number_and_nothing_else(self):
        with open(os.path.join(ROOT, LINE)) as f:
            code = [line for line in f if line.strip() and not line.startswith("//")]
        self.assertEqual(len(code), 4, "only the number belongs in " + LINE)
        self.assertRegex(code[2], r'^inline constexpr const char\* kEngineMajorMinor = "\d+\.\d+";$')

    def test_only_one_file_reads_what_a_commit_changes(self):
        found = subprocess.run(["grep", "-rlE", r'#include "avgen_build_info\.hpp"', "src", "tests", "tools"], cwd=ROOT, text=True,
                               stdout=subprocess.PIPE).stdout.split()
        self.assertEqual([f for f in found if not f.endswith(".py")], ["src/core/build_info.cpp"])


if __name__ == "__main__":
    unittest.main()
