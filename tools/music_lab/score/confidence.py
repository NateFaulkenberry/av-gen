#!/usr/bin/env python3
"""How often an answer was right at each confidence its method gave (ADR-3211).

    confidence.py --songs DIR... --engine DIR... --beats DIR... --apple DIR --out tests/data/music/confidence.json

--engine, --beats and --apple are folders of estimates (FORMAT.md): the engine's, Beat This!'s and Apple's. The songs
are split by set: FIT may set src/music/calibration.cpp's curves, HELD only tests them. The output holds counts alone,
[confidence rounded to 0.01, answers, right answers], and names no song: nothing of a dataset is in it.

What counts as right: beats and bar lines at F >= 0.8 (at 0.5 a half-speed grid would pass), a tempo within 4 % with
half and double counted as wrong, a section start within half a second, and the exact key.
"""
import argparse
import collections
import glob
import json
import os
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import score  # noqa: E402

FIT = ("aam", "cand", "gs", "generated", "core-real")
HELD = ("jazz", "msx", "bp", "late")   # late: r9 and after, converted when the curves were already set
# Candombe is in Beat This!'s training data, so it says nothing about it.
NOT_FOR_BEAT_THIS = ("cand",)
RIGHT_F = 0.8
PITCH = {"Db": "C#", "Eb": "D#", "Gb": "F#", "Ab": "G#", "Bb": "A#", "Cb": "B", "Fb": "E", "E#": "F", "B#": "C"}


def set_of(song):
    head = song.split("-")[0]
    if head[0] == "g" and head[1:].isdigit():
        return "generated"
    if head[0] == "r" and head[1:].isdigit():
        return "core-real" if int(head[1:]) <= 8 else "late"
    return head


def load(folders, song):
    for d in folders:
        p = os.path.join(d, song + ".json")
        if os.path.exists(p):
            with open(p) as f:
                return json.load(f)
    return None


def main_key(keys):
    total = collections.Counter()
    for k in keys or []:
        total[(PITCH.get(k["tonic"], k["tonic"]), k["mode"])] += (k.get("end") or 1e6) - (k.get("start") or 0.0)
    return total.most_common(1)[0][0] if total else None


def f_measure(truth, given):
    return score.f_events(np.asarray(truth, float), np.asarray(given, float), score.BEAT_WINDOW)[0]


def phase_share(beats, downbeats):
    """music::gridFromStored's confidence: the share of bar lines on the commonest beat of four."""
    if not downbeats:
        return None
    at = collections.Counter(int(np.argmin(np.abs(np.asarray(beats) - d))) % 4 for d in downbeats)
    return at.most_common(1)[0][1] / sum(at.values())


def tempo_items(truth, est, fallback=None):
    for seg in est.get("tempo") or []:
        c = seg.get("confidence", fallback)
        if c is None:
            continue
        mid = (float(seg["start"]) + float(seg["end"])) / 2
        cover = [t for t in truth["tempo"] if float(t["start"]) <= mid <= float(t["end"])]
        ref = score.dominant_tempo(cover or truth["tempo"])
        yield c, abs(float(seg["bpm"]) - ref) <= score.TEMPO_TOLERANCE * ref


def items(song, truth, engine, beats, apple):
    if engine:
        if truth.get("beats") and engine.get("beats") and engine.get("beatsConfidence") is not None:
            yield "engine beats", engine["beatsConfidence"], f_measure(truth["beats"], engine["beats"]) >= RIGHT_F
        if truth.get("downbeats") and engine.get("downbeats") and engine.get("downbeatsConfidence") is not None:
            yield "engine bars", engine["downbeatsConfidence"], f_measure(truth["downbeats"], engine["downbeats"]) >= RIGHT_F
        if truth.get("tempo"):
            for c, ok in tempo_items(truth, engine):
                yield "engine tempo", c, ok
        if truth.get("sections") and engine.get("sections"):
            starts = np.asarray([s["start"] for s in truth["sections"]], float)
            for s in engine["sections"][1:]:
                if "confidence" in s:
                    yield "engine section start", s["confidence"], bool(np.min(np.abs(starts - s["start"])) <= 0.5)
        if truth.get("keys") and engine.get("keys") and engine["keys"][0].get("confidence") is not None:
            yield "engine key", engine["keys"][0]["confidence"], main_key(engine["keys"]) == main_key(truth["keys"])
        if engine.get("steadyBeat") and truth.get("tempo"):
            yield "steady beat", engine["steadyBeat"]["confidence"], bool(engine["steadyBeat"]["steady"])
    if beats and len(beats.get("beats") or []) >= 8 and set_of(song) not in NOT_FOR_BEAT_THIS:
        if truth.get("beats"):
            yield "beat-this beats", beats["confidence"], f_measure(truth["beats"], beats["beats"]) >= RIGHT_F
        if truth.get("tempo"):
            for c, ok in tempo_items(truth, beats, beats["confidence"]):
                yield "beat-this tempo", c, ok
        share = phase_share(beats["beats"], beats.get("downbeats"))
        if truth.get("downbeats") and share is not None:
            yield "beat-this bars", share, f_measure(truth["downbeats"], beats["downbeats"]) >= RIGHT_F
    if apple:
        if truth.get("sections") and apple.get("sections"):
            starts = np.asarray([s["start"] for s in truth["sections"]], float)
            for s in apple["sections"][1:]:
                yield "apple section start", 1.0, bool(np.min(np.abs(starts - s["start"])) <= 0.5)
        if truth.get("keys") and apple.get("keys") and engine and engine.get("keys"):
            mine, theirs = main_key(apple["keys"]), main_key(engine["keys"])
            # 1 when the engine's own reading agrees, 0 when it does not: the two cases song_answers.cpp tells apart
            yield "apple key", float(mine == theirs), mine == main_key(truth["keys"])


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--songs", nargs="+", required=True)
    ap.add_argument("--engine", nargs="+", required=True)
    ap.add_argument("--beats", nargs="+", required=True)
    ap.add_argument("--apple", nargs="+", required=True)
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    counts = {"fit": {}, "held": {}}
    songs = collections.Counter()
    for root in a.songs:
        for path in sorted(glob.glob(os.path.join(root, "*", "truth.json"))):
            song = os.path.basename(os.path.dirname(path))
            half = "fit" if set_of(song) in FIT else "held" if set_of(song) in HELD else None
            with open(path) as f:
                truth = json.load(f)
            if half is None or truth.get("use") == "holdout" or song.endswith("-alt"):
                continue
            songs[half] += 1
            for claim, c, ok in items(song, truth, load(a.engine, song), load(a.beats, song), load(a.apple, song)):
                n = counts[half].setdefault(claim, {}).setdefault("%.2f" % float(c), {}).setdefault(set_of(song), [0, 0])
                n[0] += 1
                n[1] += int(bool(ok))
    out = {"what": "answers and right answers at each confidence (tools/music_lab/score/confidence.py, ADR-3211)",
           "sets": {"fit": list(FIT), "held": list(HELD)}}
    for half, claims in counts.items():
        out[half] = {c: [[float(k), sum(x[0] for x in v.values()), sum(x[1] for x in v.values())]
                         for k, v in sorted(by.items(), key=lambda kv: float(kv[0]))] for c, by in sorted(claims.items())}
    with open(a.out, "w") as f:
        f.write("{\n" + ",\n".join(" %s: %s" % (json.dumps(k), json.dumps(v) if k in ("what", "sets") else
                "{\n" + ",\n".join("  %s: %s" % (json.dumps(c), json.dumps(r, separators=(",", ":"))) for c, r in v.items()) + "\n }")
                for k, v in out.items()) + "\n}\n")
    for half, claims in counts.items():
        print("%s: %d songs" % (half, songs[half]))
        for claim, by in sorted(claims.items()):
            sets = collections.defaultdict(lambda: collections.defaultdict(lambda: [0, 0]))
            for k, v in by.items():
                for s, (n, r) in v.items():
                    b = min(int(float(k) * 10 + 1e-9), 9) / 10
                    sets[s][b][0] += n
                    sets[s][b][1] += r
            for s, bs in sorted(sets.items()):
                print("  %-22s %-9s %s" % (claim, s, "  ".join("%.1f:%d/%d" % (b, r, n) for b, (n, r) in sorted(bs.items()))))


if __name__ == "__main__":
    main()
