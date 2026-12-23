#!/usr/bin/env python3
"""Scores the E4 estimates (run_basic_pitch.py) against the dataset's MIDI notes, per stem.

  score_basic_pitch.py --songs <lab>/songs --midi-dir <lab>/unpacked/mshoxxdb --estimates <lab>/estimates/basic_pitch --out report.json

Target (04-targets.md): adopt if the median over stems of the note F-score (onset within 50 ms and pitch within 50
cents, offsets ignored) is at least 0.60. Also reported: pitch class only (octave errors forgiven), onset only, and
the two things an agent would use:
* pitch range: the 5th and 95th percentile pitch of a stem's notes, estimate against truth, in semitones;
* rise or fall: in each 8 s window with at least three true notes in each half, does the mean pitch of the second
  half sit above or below the first by at least one semitone, and does the estimate say the same.
"""
import argparse
import glob
import json
import os
import statistics
import sys

import numpy as np

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mir_eval  # noqa: E402
import common  # noqa: E402
from run_basic_pitch import midi_file  # noqa: E402

ONSET_TOL = 0.05
WINDOW = 8.0
MIN_PER_HALF = 3
TREND = 1.0           # semitones


def _hz(p):
    return 440.0 * 2.0 ** ((np.asarray(p, float) - 69.0) / 12.0)


def note_f(ref, est, pitch_class=False, onset_only=False):
    """ref, est: arrays of [start, end, pitch]. Returns (F, precision, recall)."""
    if len(ref) == 0:
        return None
    if len(est) == 0:
        return 0.0, 0.0, 0.0
    ref, est = np.asarray(ref, float), np.asarray(est, float)
    rp, ep = ref[:, 2], est[:, 2]
    if pitch_class:                                   # one octave: the same class is the same pitch, the next is 100 cents away
        rp, ep = 60 + rp % 12, 60 + ep % 12
    if onset_only:
        rp, ep = np.full(len(rp), 60.0), np.full(len(ep), 60.0)
    p, r, f, _ = mir_eval.transcription.precision_recall_f1_overlap(
        ref[:, :2], _hz(rp), est[:, :2], _hz(ep), onset_tolerance=ONSET_TOL, pitch_tolerance=50.0, offset_ratio=None)
    return float(f), float(p), float(r)


def pitch_range(notes):
    if len(notes) == 0:
        return None
    p = np.asarray(notes, float)[:, 2]
    return float(np.percentile(p, 5)), float(np.percentile(p, 95))


def _trend(notes, lo, hi):
    """+1, -1, 0 for the window [lo, hi): second half against first half; None when a half has too few notes."""
    n = np.asarray(notes, float).reshape(-1, 3)
    mid = (lo + hi) / 2
    a = n[(n[:, 0] >= lo) & (n[:, 0] < mid), 2]
    b = n[(n[:, 0] >= mid) & (n[:, 0] < hi), 2]
    return a, b


def direction_agreement(ref, est, duration):
    """Over windows where the truth clearly rises or falls: how often the estimate agrees, says flat, or is silent."""
    out = {"windows": 0, "agree": 0, "flat": 0, "opposite": 0, "silent": 0}
    lo = 0.0
    while lo + WINDOW <= duration + 1e-9:
        ra, rb = _trend(ref, lo, lo + WINDOW)
        if len(ra) >= MIN_PER_HALF and len(rb) >= MIN_PER_HALF:
            d = rb.mean() - ra.mean()
            if abs(d) >= TREND:
                out["windows"] += 1
                ea, eb = _trend(est, lo, lo + WINDOW)
                if len(ea) == 0 or len(eb) == 0:
                    out["silent"] += 1
                else:
                    e = eb.mean() - ea.mean()
                    if abs(e) < TREND:
                        out["flat"] += 1
                    elif (e > 0) == (d > 0):
                        out["agree"] += 1
                    else:
                        out["opposite"] += 1
        lo += WINDOW
    return out


def read_midi_notes(path):
    """[start, end, pitch] of every note, in seconds through the file's tempo map (mido, which also reads the files
    pretty_midi rejects as 'corrupt' for a very large last tick)."""
    import mido
    t, on, notes = 0.0, {}, []
    for msg in mido.MidiFile(path):
        t += msg.time
        if msg.type == "note_on" and msg.velocity > 0:
            on.setdefault((msg.channel, msg.note), []).append(t)
        elif msg.type in ("note_off", "note_on") and on.get((msg.channel, msg.note)):
            s0 = on[(msg.channel, msg.note)].pop(0)
            notes.append([s0, max(t, s0 + 0.01), msg.note])
    return sorted(notes)


def role_of(stem):
    return "bass" if stem.startswith("bass") else "lead" if stem.startswith("mel") else "other"


def score_stem(ref, est_notes, duration):
    est = [[s, e, p] for s, e, p, _ in est_notes]
    out = {"refNotes": len(ref), "estNotes": len(est)}
    for name, kw in (("noteF", {}), ("pitchClassF", {"pitch_class": True}), ("onsetF", {"onset_only": True})):
        r = note_f(ref, est, **kw)
        out[name] = None if r is None else r[0]
        if name == "noteF" and r:
            out["precision"], out["recall"] = r[1], r[2]
    # diagnostic only: the best whole-octave shift of the estimate, picked using the truth, so an upper bound. A stem
    # whose MIDI is written an octave off the sound the instrument makes would otherwise look like a failure of the model
    best = max(((note_f(ref, [[s, e, p + k] for s, e, p in est]) or (0,))[0], k) for k in (-24, -12, 0, 12, 24)) if est and ref else (0.0, 0)
    out["noteFBestOctave"], out["bestOctaveShift"] = best[0], best[1]
    rr, er = pitch_range(ref), pitch_range(est)
    if rr and er:
        out["lowErr"], out["highErr"] = er[0] - rr[0], er[1] - rr[1]
        out["rangeWithin2"] = abs(er[0] - rr[0]) <= 2 and abs(er[1] - rr[1]) <= 2
        out["refRange"], out["estRange"] = rr, er
    elif rr:
        out["rangeWithin2"] = False
    out["direction"] = direction_agreement(ref, est, duration)
    return out


def med(xs):
    xs = [x for x in xs if x is not None]
    return statistics.median(xs) if xs else None


def summarise(stems):
    def agg(rows):
        d = {"stems": len(rows), "noteFMedian": med(r["noteF"] for r in rows),
             "pitchClassFMedian": med(r["pitchClassF"] for r in rows),
             "noteFBestOctaveMedian": med(r["noteFBestOctave"] for r in rows),
             "stemsWithOctaveShift": sum(1 for r in rows if r["bestOctaveShift"] != 0), "onsetFMedian": med(r["onsetF"] for r in rows),
             "noteFMean": float(np.mean([r["noteF"] for r in rows])) if rows else None,
             "stemsAtLeast060": sum(1 for r in rows if r["noteF"] >= 0.60),
             "rangeWithin2Share": float(np.mean([bool(r.get("rangeWithin2")) for r in rows])) if rows else None,
             "lowErrMedianAbs": med(abs(r["lowErr"]) for r in rows if "lowErr" in r),
             "highErrMedianAbs": med(abs(r["highErr"]) for r in rows if "highErr" in r)}
        dd = {k: sum(r["direction"][k] for r in rows) for k in ("windows", "agree", "flat", "opposite", "silent")}
        d["direction"] = dict(dd, agreeShare=dd["agree"] / dd["windows"] if dd["windows"] else None,
                              oppositeShare=dd["opposite"] / dd["windows"] if dd["windows"] else None)
        return d
    scored = [s for s in stems if s["noteF"] is not None]
    out = {"all": agg(scored)}
    for role in ("lead", "bass", "other"):
        rows = [s for s in scored if s["role"] == role]
        if rows:
            out[role] = agg(rows)
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--songs", nargs="+", required=True)
    ap.add_argument("--midi-dir", required=True)
    ap.add_argument("--estimates", required=True)
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    truths = {t["id"]: (d, t) for _, d, t in common.select_songs(a.songs, ["msx-*"])}
    stems = []
    for p in sorted(glob.glob(os.path.join(a.estimates, "*.json"))):
        e = json.load(open(p))
        sid, stem = e["song"], e["input"].split(":", 1)[1]
        d, t = truths[sid]
        ref = read_midi_notes(midi_file(a.midi_dir, t, stem))
        r = score_stem(ref, e["noteEvents"], float(t["durationSeconds"]))
        r.update(song=sid, stem=stem, role=role_of(stem), seconds=e["cost"]["seconds"], peakMemoryMb=e["cost"]["peakMemoryMb"])
        stems.append(r)
    rep = {"summary": summarise(stems), "stems": stems,
           "cost": {"secondsMedian": med(s["seconds"] for s in stems), "secondsMax": max((s["seconds"] for s in stems), default=None),
                    "peakMemoryMbMedian": med(s["peakMemoryMb"] for s in stems)}}
    with open(a.out, "w") as f:
        json.dump(rep, f, indent=1)
    print(json.dumps({"summary": rep["summary"], "cost": rep["cost"]}, indent=1))
    return 0


if __name__ == "__main__":
    sys.exit(main())
