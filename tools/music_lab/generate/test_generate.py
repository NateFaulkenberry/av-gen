#!/usr/bin/env python3
"""Tests for the generated music-lab songs.   python3 -B tools/music_lab/generate/test_generate.py

Covers: two runs give byte-identical files; the independent checker passes good output; the checker FAILS on
deliberately damaged truth (a moved onset, a wrong key, a wrong activity span, a wrong tempo, a wrong relation lag,
a licence/use rule break, a stem that does not sum); and two properties the songs promise (G7's chorus 2 is chorus 1
plus one stem; G8's harmonic-only change holds loudness within 0.5 dB).
"""
import copy
import hashlib
import json
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))

import numpy as np  # noqa: E402

import check_songs  # noqa: E402  (the checker reads only WAVs and truth.json; it never imports the generator)

GEN = HERE / "make_songs.py"
RATE = 48000


def run_gen(out, only):
    subprocess.run([sys.executable, "-B", str(GEN), "--out", str(out), "--only", only], check=True,
                   capture_output=True)


def tree_hashes(root):
    return {str(p.relative_to(root)): hashlib.sha256(p.read_bytes()).hexdigest()
            for p in sorted(Path(root).rglob("*")) if p.is_file()}


def load_truth(d, sid):
    return json.loads((Path(d) / sid / "truth.json").read_text())


def save_truth(d, sid, t):
    (Path(d) / sid / "truth.json").write_text(json.dumps(t, indent=1))


class Generated(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix="musiclab-test-"))
        cls.a, cls.b = cls.tmp / "a", cls.tmp / "b"
        run_gen(cls.a, "g4,g6")
        run_gen(cls.b, "g4,g6")

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def damaged(self):
        d = self.tmp / ("dmg-%s" % self.id().split(".")[-1])
        if d.exists():
            shutil.rmtree(d)
        shutil.copytree(self.a, d)
        return d

    def failures(self, d, sid):
        return check_songs.check_song(Path(d) / sid)

    def assertFails(self, fails, *needles):
        self.assertTrue(fails, "the checker passed damaged output")
        text = "\n".join(fails)
        for n in needles:
            self.assertIn(n, text)

    # ---- determinism and the good case
    def test_two_runs_are_byte_identical(self):
        ha, hb = tree_hashes(self.a), tree_hashes(self.b)
        self.assertEqual(ha, hb)
        self.assertGreater(len(ha), 8)

    def test_checker_passes_good_output(self):
        for sid in ("g4-polyrhythm", "g6-relations"):
            self.assertEqual(self.failures(self.a, sid), [], sid)

    # ---- damaged truth
    def test_moved_onset_fails(self):
        d = self.damaged()
        t = load_truth(d, "g4-polyrhythm")
        t["onsets"]["four"][20] += 0.040
        save_truth(d, "g4-polyrhythm", t)
        self.assertFails(self.failures(d, "g4-polyrhythm"), "onsets.four")

    def test_missing_onset_fails(self):
        d = self.damaged()
        t = load_truth(d, "g4-polyrhythm")
        del t["onsets"]["three"][10]
        save_truth(d, "g4-polyrhythm", t)
        self.assertFails(self.failures(d, "g4-polyrhythm"), "onsets.three")

    def test_wrong_key_fails(self):
        d = self.damaged()
        t = load_truth(d, "g4-polyrhythm")
        t["keys"][0]["tonic"], t["keys"][0]["mode"] = "F#", "major"
        save_truth(d, "g4-polyrhythm", t)
        self.assertFails(self.failures(d, "g4-polyrhythm"), "keys[0]")

    def test_wrong_activity_fails(self):
        d = self.damaged()
        t = load_truth(d, "g4-polyrhythm")
        span = t["activity"]["three"][0]
        span[0] += 4.0
        save_truth(d, "g4-polyrhythm", t)
        self.assertFails(self.failures(d, "g4-polyrhythm"), "activity.three")

    def test_wrong_tempo_fails(self):
        d = self.damaged()
        t = load_truth(d, "g4-polyrhythm")
        t["tempo"][0]["bpm"] = t["tempo"][0]["bpmEnd"] = 120.0
        save_truth(d, "g4-polyrhythm", t)
        self.assertFails(self.failures(d, "g4-polyrhythm"), "tempo")

    def test_wrong_relation_lag_fails(self):
        d = self.damaged()
        t = load_truth(d, "g6-relations")
        for r in t["relations"]:
            if r["a"] == "kick" and r["b"] == "bass":
                r["lagMs"] = 60
        save_truth(d, "g6-relations", t)
        self.assertFails(self.failures(d, "g6-relations"), "relations")

    def test_licence_rule_fails(self):
        d = self.damaged()
        t = load_truth(d, "g4-polyrhythm")
        t["licence"] = "CC-BY-NC-4.0"
        save_truth(d, "g4-polyrhythm", t)
        self.assertFails(self.failures(d, "g4-polyrhythm"), "licence")

    def test_missing_field_fails(self):
        d = self.damaged()
        t = load_truth(d, "g4-polyrhythm")
        del t["downbeats"]
        save_truth(d, "g4-polyrhythm", t)
        self.assertFails(self.failures(d, "g4-polyrhythm"), "downbeats")

    def test_stem_that_does_not_sum_fails(self):
        d = self.damaged()
        p = d / "g4-polyrhythm" / "four.wav"
        data, _ = check_songs.read_wav(p)
        data = data.copy()
        data[RATE * 10:RATE * 11] *= 0.5
        sys.path.insert(0, str(HERE))
        import songlib
        p.write_bytes(songlib.mf.wav_bytes(data))
        self.assertFails(self.failures(d, "g4-polyrhythm"), "sum")


class Promises(unittest.TestCase):
    """G7 and G8 promise things the generic checker does not know about."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix="musiclab-test-"))
        run_gen(cls.tmp, "g7,g8")

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def test_chorus_two_is_chorus_one_plus_strings(self):
        sid = "g7-two-choruses"
        t = load_truth(self.tmp, sid)
        ch = [s for s in t["sections"] if s["label"] == "chorus"]
        self.assertEqual([c["occurrence"] for c in ch], [0, 1])
        self.assertEqual(ch[0]["group"], ch[1]["group"])
        a0, a1 = [int(round(c["start"] * RATE)) for c in ch]
        n = int(round((ch[0]["end"] - ch[0]["start"]) * RATE))
        stems = {k: check_songs.read_wav(self.tmp / sid / v["file"])[0] for k, v in t["audio"]["stems"].items()}
        added = [k for k, x in stems.items() if np.abs(x[a0:a0 + n]).max() < 1e-9 and np.abs(x[a1:a1 + n]).max() > 1e-4]
        self.assertEqual(added, ["strings"])
        for k, x in stems.items():
            if k != "strings":
                self.assertTrue(np.array_equal(x[a0:a0 + n], x[a1:a1 + n]), k)

    def test_harmonic_only_change_holds_loudness(self):
        sid = "g8-traps"
        t = load_truth(self.tmp, sid)
        change = t["keys"][1]["start"]
        mix, _ = check_songs.read_wav(self.tmp / sid / "mix.wav")
        a = int(round(change * RATE))
        bar = int(round((t["downbeats"][1] - t["downbeats"][0]) * RATE))

        def level(x):
            return 10 * np.log10(np.mean(x.astype(np.float64) ** 2))

        for bars in (1, 2, 3, 4):      # whole bars, so every window holds the same number of kicks
            diff = abs(level(mix[a:a + bars * bar]) - level(mix[a - bars * bar:a]))
            self.assertLess(diff, 0.5, "%d bars: %.3f dB" % (bars, diff))

    def test_g8_has_no_drop(self):
        t = load_truth(self.tmp, "g8-traps")
        self.assertEqual([e for e in t["events"] if e["type"] == "drop"], [])
        self.assertTrue(any(e["type"] == "build" and "ambiguous" in e for e in t["events"]))

    def test_g8_noise_bursts_are_not_hits(self):
        t = load_truth(self.tmp, "g8-traps")
        self.assertEqual(t["onsets"]["noise"], [])


if __name__ == "__main__":
    unittest.main()
