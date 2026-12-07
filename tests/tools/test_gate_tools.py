#!/usr/bin/env python3
"""tools/gate/*.py checks (ADR-2390): the reference record's keys, comparisons and invalidation, and the duration lister.
Runs in a temporary directory, never touches the real cache (AVGEN_REF_CACHE is pointed at it), takes no lock and uses
no GPU. The CPU suite runs it as "[gate][adr2390]"; exit 0 = every check passed."""
import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SPEC = importlib.util.spec_from_file_location("mainref", ROOT / "tools/gate/mainref.py")
mainref = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(mainref)


def git(tree, *args):
    return subprocess.run(["git", "-C", str(tree), *args], capture_output=True, text=True, check=True).stdout.strip()


class Tmp(unittest.TestCase):
    def setUp(self):
        self.td = tempfile.TemporaryDirectory()
        self.root = Path(self.td.name).resolve()
        os.environ["AVGEN_REF_CACHE"] = str(self.root / "cache")

    def tearDown(self):
        os.environ.pop("AVGEN_REF_CACHE", None)
        self.td.cleanup()

    def tree(self, name="main", build="Release", extra=""):
        t = self.root / name
        (t / "build/release").mkdir(parents=True)
        git(self.root, "init", "-q", str(t))
        (t / "f").write_text(name)
        git(t, "add", "f")
        git(t, "-c", "user.name=t", "-c", "user.email=t@t", "commit", "-q", "-m", "x")
        (t / "build/release/CMakeCache.txt").write_text(
            f"CMAKE_BUILD_TYPE:STRING={build}\nCMAKE_CXX_COMPILER:FILEPATH=/usr/bin/c++\nAVGEN_BUILD_TESTS:BOOL=ON\n{extra}")
        return t


class RecordKeys(Tmp):
    def test_key_is_full_commit_and_config(self):
        t = self.tree()
        d = mainref.record_dir(t, "build/release")
        self.assertEqual(d.parent.name, git(t, "rev-parse", "HEAD"))
        self.assertEqual(len(d.parent.name), 40)
        self.assertTrue(d.name.startswith("release-"))
        self.assertTrue(str(d).startswith(str(self.root / "cache")))

    def test_another_config_or_commit_is_another_record(self):
        t = self.tree()
        base = mainref.record_dir(t, "build/release")
        (t / "build/release/CMakeCache.txt").write_text(
            "CMAKE_BUILD_TYPE:STRING=Release\nCMAKE_CXX_COMPILER:FILEPATH=/usr/bin/c++\nAVGEN_BUILD_TESTS:BOOL=OFF\n")
        self.assertNotEqual(mainref.record_dir(t, "build/release"), base, "an AVGEN_ switch is part of the key")
        (t / "g").write_text("g")
        git(t, "add", "g")
        git(t, "-c", "user.name=t", "-c", "user.email=t@t", "commit", "-q", "-m", "y")
        self.assertNotEqual(mainref.record_dir(t, "build/release").parent, base.parent, "a new commit is a new record")

    def test_same_config_in_two_worktrees_shares_one_record(self):
        a, b = self.tree("a"), self.tree("b")
        # different commits (different file content), same config
        self.assertEqual(mainref.record_dir(a, "build/release").name, mainref.record_dir(b, "build/release").name)

    def test_cache_inside_a_checkout_is_refused(self):
        (self.root / "cache").mkdir()
        (self.root / ".git").mkdir()
        with self.assertRaises(SystemExit):
            mainref.cache_root()

    def test_save_load_and_schema(self):
        t = self.tree()
        d = mainref.record_dir(t, "build/release")
        self.assertEqual(mainref.load(d)["parts"], {})
        mainref.save(d, {"schema": mainref.SCHEMA, "parts": {"gpu": {"failure_names": ["a"]}}})
        self.assertEqual(mainref.load(d)["parts"]["gpu"]["failure_names"], ["a"])
        (d / "record.json").write_text(json.dumps({"schema": 999, "parts": {"gpu": {}}}))
        self.assertEqual(mainref.load(d)["parts"], {}, "a record of another schema is not read")
        self.assertEqual([p.name for p in d.glob(".record-*")], [], "no temp file left behind")

    def test_invalidate_by_commit_prefix_and_all(self):
        t = self.tree()
        d = mainref.record_dir(t, "build/release")
        mainref.save(d, {"schema": mainref.SCHEMA, "parts": {}})
        ns = type("A", (), {"all": False, "commit": git(t, "rev-parse", "HEAD")[:12], "tree": "", "older_than": None})
        mainref.cmd_invalidate(ns)
        self.assertFalse(d.exists())
        mainref.save(d, {"schema": mainref.SCHEMA, "parts": {}})
        ns.commit = ""
        ns.all = True
        mainref.cmd_invalidate(ns)
        self.assertFalse((self.root / "cache").exists())


class Comparisons(unittest.TestCase):
    def test_diff_md5(self):
        ref = {"1.png": "a", "2.png": "b"}
        self.assertTrue(mainref.diff_md5(ref, dict(ref))["identical"])
        d = mainref.diff_md5(ref, {"1.png": "a", "2.png": "X"})
        self.assertFalse(d["identical"])
        self.assertEqual(d["different"], ["2.png"])
        self.assertEqual(mainref.diff_md5(ref, {"1.png": "a"})["only_ref"], ["2.png"])
        self.assertEqual(mainref.diff_md5(ref, {**ref, "3.png": "c"})["only_head"], ["3.png"])
        self.assertFalse(mainref.diff_md5(ref, {})["identical"], "an empty head is never 'identical'")

    def test_new_failures(self):
        d = mainref.new_failures(["old", "gone"], ["old", "fresh"])
        self.assertEqual((d["new"], d["fixed"], d["still"]), (["fresh"], ["gone"], ["old"]))

    def test_parts_spec(self):
        self.assertEqual(mainref.parse_parts("gpu,cpu"), ({"gpu", "cpu"}, []))
        parts, renders = mainref.parse_parts("renders:liminal,cel;gpu")
        self.assertEqual((parts, renders), ({"renders", "gpu"}, ["liminal", "cel"]))
        self.assertEqual(mainref.parse_parts("renders")[1], ["liminal", "cel", "arl"])

    def test_every_standard_render_is_defined(self):
        for n in ("liminal", "cel", "arl", "nd-08", "nd-25", "nd-45"):
            d = mainref.entry_def(n)
            self.assertEqual(set(d), {"project", "range", "size", "fps"})
        with self.assertRaises(SystemExit):
            mainref.entry_def("nope")


class Slowest(Tmp):
    def test_lists_and_fails_without_durations(self):
        log = self.root / "l.log"
        log.write_text("noise\n0.500 s: slow case\n0.001 s: quick\n12.000 s: the slowest one, with a comma\n")
        out = subprocess.run([sys.executable, str(ROOT / "tools/gate/slowest.py"), str(log), "-n", "2"],
                             capture_output=True, text=True)
        self.assertEqual(out.returncode, 0)
        self.assertIn("the slowest one, with a comma", out.stdout.splitlines()[1])
        self.assertNotIn("quick", out.stdout)
        empty = self.root / "e.log"
        empty.write_text("no durations here\n")
        self.assertEqual(subprocess.run([sys.executable, str(ROOT / "tools/gate/slowest.py"), str(empty)],
                                        capture_output=True, text=True).returncode, 1)


if __name__ == "__main__":
    unittest.main(verbosity=1)
