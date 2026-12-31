#!/usr/bin/env python3
"""tools/ci/whats_new.py: which titles become What's New, with which number (ADR-3418).

    python3 tools/ci/test_whats_new.py"""
import json, os, subprocess, sys, unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import test_version  # noqa: E402  the same made-up repositories
import whats_new  # noqa: E402


class Titles(unittest.TestCase):
    def test_real_titles(self):
        shown = {
            "Merge: AV Gen.app has an icon": "AV Gen.app has an icon.",
            "Merge: shader layers can draw the sound wave, and colours can follow the chord": "Shader layers can draw the sound wave, and colours can follow the chord.",
            "Merge: results panel keeps its view, clips play their sound (ADR-3379)": "Results panel keeps its view, clips play their sound.",
            "Merge: grass that no longer stretches (ADR-3259 to 3263)": "Grass that no longer stretches.",
        }
        for title, text in shown.items():
            self.assertEqual(whats_new.sentence(title, ""), text)
        for title in ("Merge: two Studio tests set themselves up properly", "Merge: the big update into the installer branch",
                      "Merge origin/main into integrate/share", "Merge feat/installer into integrate/share", "WIP: autosave",
                      "Merge: CI has 150 minutes", "Merge: df7964713", "Merge: parameter.set_x takes a list", "Merge: application.cpp is split",
                      "Generated tool files: look pickers", "Merge: "):
            self.assertIsNone(whats_new.sentence(title, ""), title)

    def test_a_line_of_its_own_wins(self):
        self.assertEqual(whats_new.sentence("Merge feat/x", "grass bends"), "Grass bends.")
        self.assertIsNone(whats_new.sentence("Merge: grass bends", "none"))


class History(test_version.Version):
    # Only the repositories are wanted, not the version tests again.
    for _name in [n for n in dir(test_version.Version) if n.startswith("test_")]:
        locals()[_name] = None
    del _name

    def say(self, *args):
        return subprocess.run([sys.executable, HERE + "/whats_new.py", "--repo", self.repo, *args], env=self.env, text=True,
                              check=True, stdout=subprocess.PIPE).stdout

    def entries(self, *args):
        return [(e["version"], e["text"]) for e in json.loads(self.say(*args))["entries"]]

    def test_each_line_has_the_number_its_build_had(self):
        self.commit("Merge: before")
        self.git("checkout", "-q", "-b", "side")
        self.commit("Merge: inside a branch")
        self.commit("work")
        self.git("checkout", "-q", "main")
        self.git("merge", "-q", "--no-ff", "side", "-m", "Merge: grass bends")
        self.commit("small thing")
        self.push()
        self.assertEqual(self.version(), "0.3.5")
        self.assertEqual(json.loads(self.say())["version"], "0.3.5")
        self.assertEqual(self.entries(), [("0.3.4", "Grass bends."), ("0.3.1", "Before.")])
        self.assertEqual(self.entries("--since", "0.3.1"), [("0.3.4", "Grass bends.")])
        self.assertEqual(self.entries("--last", "1"), [("0.3.4", "Grass bends.")])
        self.assertEqual(self.say("--since", "0.3.4", "--text"), "- Small fixes.\n")
        self.number("0.4")
        self.commit("Merge: new things")
        self.assertEqual(self.entries(), [("0.4.1", "New things."), ("0.3.4", "Grass bends."), ("0.3.1", "Before.")])

    def test_a_trailer_in_the_message(self):
        self.commit("Merge feat/a\n\nWords.\n\nWhats-new: Takes can be\n  trimmed.\nCo-Authored-By: t <t@example.com>")
        self.commit("Merge: hidden\n\nWhats-new: none")
        self.assertEqual(self.entries(), [("0.3.1", "Takes can be trimmed.")])


if __name__ == "__main__":
    unittest.main()
