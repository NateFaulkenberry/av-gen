#!/usr/bin/env python3
"""The Music Lab's generated songs G1 to G8 (docs/music-intelligence/03-plan.md, package A).

    python3 tools/music_lab/generate/make_songs.py --out DIR [--only g1,g2]

Writes DIR/<id>/{mix.wav, <stem>.wav ..., truth.json} and DIR/index.json (ids, duration, sha256 of each file).
Deterministic: a seeded PCG64 per song, 48 kHz float32 stereo, stems at mix level so a plain sum is the mix. Every
event in truth.json is one this script wrote; check_songs.py checks them against the audio without importing this
file. The format is tools/music_lab/FORMAT.md. Standard library and numpy only.
"""
import argparse
import json
import math
import sys
from pathlib import Path

sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parent))

import numpy as np  # noqa: E402

from songlib import (RATE, Song, beat_lists, chord_label, gated, mf, mtof, q, sections_json, synth, tt,  # noqa: E402
                     voicing)

SAW = ((1, 1.0), (2, 0.5), (3, 0.33), (4, 0.25), (5, 0.2))
SQUARE = ((1, 1.0), (3, 0.33), (5, 0.2), (7, 0.14))


# --------------------------------------------------------------------------------------------------- shared sounds
def open_hat(rng, amp=0.28):
    return mf.band_noise(rng, 0.2, 6000, 16000, amp, 0.001, 0.05)


def closed_hat(rng, amp=0.32):
    return mf.hat(rng, amp)


def clap(rng, amp=0.4):
    a = mf.band_noise(rng, 0.16, 900, 5000, amp, 0.001, 0.045)
    return a


def tom(hz, amp=0.6, dur=0.4):
    t = tt(dur)
    f = hz * (1.0 + 0.6 * np.exp(-t / 0.04))
    seg = amp * np.sin(2 * np.pi * np.cumsum(f) / RATE) * np.exp(-t / 0.15)
    return mf._fade_tail(seg, 0.01)


def pluck(hz, dur, amp=0.3, tau=0.2, partials=((1, 1.0), (2, 0.5), (3, 0.3)), detune=(0.0,)):
    return synth(hz, dur, partials=partials, attack=0.002, release=0.02, tau=tau, amp=amp, detune=detune)


def stab(midis, dur=0.26, amp=0.1):
    out = None
    for m in midis:
        v = synth(mtof(m), dur, partials=((1, 1.0), (2, 0.5), (3, 0.3), (4, 0.15)), attack=0.002, release=0.03,
                  tau=0.12, amp=amp, detune=(-8.0, 8.0))
        out = v if out is None else out + v
    return out


def pad_block(s, key, t0, t1, fin, fout, midis, partials, amp, detune, rng, pan=0.0, gain=1.0):
    """A sustained, slowly breathing chord from t0 to t1 with equal-power fades (fin, fout seconds, 0 for none)."""
    n = int(round((t1 - t0) * RATE))
    t = np.arange(n) / RATE
    out = np.zeros(n)
    wsum = sum(w for _, w in partials)
    for m in midis:
        f0 = mtof(m)
        for c in detune:
            f = f0 * 2.0 ** (c / 1200.0)
            ph = rng.random() * 2 * np.pi
            lf, lp = 0.07 + 0.08 * rng.random(), rng.random() * 2 * np.pi
            v = np.zeros(n)
            for k, w in partials:
                if f * k < 12000:
                    v += w * np.sin(2 * np.pi * f * k * t + k * ph)
            out += v * (1.0 + 0.25 * np.sin(2 * np.pi * lf * t + lp))
    out *= amp / (wsum * len(midis) * len(detune))
    env = np.ones(n)
    if fin > 0:
        env *= np.sin(0.5 * np.pi * np.clip(t / fin, 0, 1))
    if fout > 0:
        env *= np.sin(0.5 * np.pi * np.clip(((n / RATE) - t) / fout, 0, 1))
    s.add(key, t0, out * env, gain=gain, pan=pan)


def pick_note(rng, prev, scale_pcs, chord_pcs, lo, hi, reach=5):
    cands = [m for m in range(lo, hi + 1) if m % 12 in scale_pcs and abs(m - prev) <= reach]
    w = np.array([3.0 if m % 12 in chord_pcs else 1.0 for m in cands])
    return int(rng.choice(cands, p=w / w.sum()))


def chord_pcs(pc, quality):
    return {(pc + i) % 12 for i in (0, 4, 7) if quality in ("maj", "maj7", "dom7", "maj9")} | \
           {(pc + i) % 12 for i in (0, 3, 7) if quality.startswith("min")}


def tempo_const(bpm, dur):
    return [{"start": 0.0, "end": q(dur), "bpm": bpm, "bpmEnd": bpm}]


def ev(type_, a, b, stems=(), ambiguous=False):
    return {"type": type_, "start": q(a), "end": q(b), "stems": list(stems), "ambiguous": ambiguous}


# ------------------------------------------------------------------------------------------------------------- G1
def g1(out):
    bpm = 124.0
    spb = 60.0 / bpm
    bar = 4 * spb
    NB = 64
    s = Song("g1-house", "House with a build and a drop", NB * bar, 101)
    rng = s.rng
    for k, r, lab, on in [("kick", "drums", "Kick", True), ("hats", "drums", "Hats", True),
                          ("bass", "bass", "Bass", True), ("chords", "harmony", "Chord stabs", True),
                          ("lead", "melody", "Lead", True), ("riser", "fx", "Riser", False)]:
        s.stem(k, r, lab, on)
    step = spb / 4

    def T(b, st):
        return (b * 16 + st) * step

    prog = [(9, "min7"), (5, "maj7"), (2, "min7"), (4, "dom7")]   # A F D E: A harmonic minor
    scale = {9, 11, 0, 2, 4, 5, 8}

    for b in list(range(0, 24)) + list(range(40, 64)):
        for beat in range(4):
            s.add("kick", T(b, beat * 4), mf.kick(0.95), gain=0.9 + 0.1 * rng.random())

    def hat(b, st, vel, op=False):
        s.add("hats", T(b, st), open_hat(rng) if op else closed_hat(rng), gain=vel, pan=0.3)

    for b in list(range(4, 24)) + list(range(40, 62)):
        fill = b % 8 == 7
        for st in range(16):
            if st % 4 == 2:
                hat(b, st, 0.85 + 0.15 * rng.random(), True)
            elif st % 4 == 0:
                hat(b, st, 0.45 + 0.1 * rng.random())
            elif fill or rng.random() < 0.5:
                hat(b, st, 0.25 + 0.25 * rng.random())
    for b in range(34, 40):                       # the build: all sixteenths, thirty-seconds in the last bar
        sub = 2 if b == 39 else 1
        for k in range(16 * sub):
            p = ((b - 34) * 16 + k / sub) / 96.0
            hat(b, k / sub, 0.2 + 0.75 * p)

    for b in list(range(8, 24)) + list(range(40, 60)):
        pc, qual = prog[b % 4]
        root = 33 + ((pc - 33) % 12)
        last = (15, root + 12) if rng.random() < 0.4 else (14, root)
        notes = [(T(b, 2), 2.5 * step, root, 1.0), (T(b, 6), 2.5 * step, root, 0.9),
                 (T(b, 10), 2.5 * step, root, 1.0), (T(b, last[0]), 1.5 * step, last[1], 0.85)]
        for t, d, m, v in gated(notes):
            s.add("bass", t, synth(mtof(m), d, partials=((1, 1.0), (2, 0.6), (3, 0.3)), attack=0.002, release=0.02,
                                   amp=0.55), gain=v)

    for b in range(4, 60):
        pc, qual = prog[b % 4]
        pat = [0, 8] if (b < 8 or 24 <= b < 40) else ([0, 3, 6, 8, 10, 13, 15] if 40 <= b < 56 else [0, 3, 6, 10, 13])
        mids = voicing(pc, qual, low=57, invert=(b // 4) % 3)
        for st in pat:
            v = 1.0 if st == 0 else 0.6 + 0.3 * rng.random()
            s.add("chords", T(b, st), stab(mids), gain=v, pan=-0.2)

    prev = 76
    for b in list(range(16, 32)) + list(range(40, 56)):
        pc, qual = prog[b % 4]
        cp = chord_pcs(pc, "min" if qual.startswith("min") else "maj")
        if 24 <= b < 32:
            pat = [0, 8]
            lens = [8 * step, 8 * step]
        else:
            tmpl = [[0, 3, 6, 10, 12], [0, 2, 4, 7, 10, 14], [0, 6, 8, 11]][int(rng.integers(3))]
            pat = tmpl
            lens = [((tmpl[i + 1] if i + 1 < len(tmpl) else 16) - st) * step for i, st in enumerate(tmpl)]
        lo, hi = (72, 88) if 40 <= b < 56 else (69, 84)
        notes = []
        for st, ln in zip(pat, lens):
            prev = pick_note(rng, prev, scale, cp, lo, hi)
            notes.append((T(b, st), ln, prev, 0.75 + 0.25 * rng.random()))
        for t, d, m, v in gated(notes):
            s.add("lead", t, synth(mtof(m), d, partials=SQUARE, attack=0.003, release=0.02, amp=0.2,
                                   detune=(-9.0, 9.0)), gain=v, pan=0.15)

    dur = 8 * bar
    t = tt(dur)
    p = t / dur
    f = 200.0 * (12.5 ** p)
    nz = rng.standard_normal(len(t))
    nz = (1 - p) * nz + p * np.concatenate([[0.0], np.diff(nz)])
    seg = (0.5 * np.sin(2 * np.pi * np.cumsum(f) / RATE) + 0.35 * nz) * (p ** 2) * 0.55
    s.add("riser", T(32, 0), mf._fade_tail(seg, 0.01))

    events = [ev("break", T(24, 0), T(32, 0), ["chords", "lead"]), ev("build", T(32, 0), T(40, 0), ["riser", "hats"]),
              ev("drop", T(40, 0), T(40, 0), ["kick", "bass", "lead", "chords", "hats"])]
    beats, downs = beat_lists([i * spb for i in range(NB * 4)], 4)
    chords = [{"start": q(T(b, 0)), "end": q(T(b + 1, 0)), "label": chord_label(*prog[b % 4])} for b in range(4, 60)]
    secs = sections_json([(0, T(8, 0), "intro", "A"), (T(8, 0), T(24, 0), "groove", "B"),
                          (T(24, 0), T(32, 0), "breakdown", "C"), (T(32, 0), T(40, 0), "build", "D"),
                          (T(40, 0), T(56, 0), "drop", "E"), (T(56, 0), s.duration, "outro", "F")])
    notes = ["124 BPM, 4/4, A minor (harmonic: chords Am F Dm E, labelled by triad). Beats are quarter notes.",
             "Entrance and exit events are the stems' own activity edges. A drop is an instant: start equals end.",
             "The build is bars 33-40: riser plus sixteenth hats rising in level, thirty-seconds in the last bar; kick "
             "and bass are out. The riser is a slow swell, so it has no onsets."]
    return s.finish(out, tempo=tempo_const(bpm, s.duration), meter=[{"start": 0.0, "beatsPerBar": 4, "beatUnit": 4}],
                    beats=beats, downbeats=downs, sections=secs,
                    keys=[{"start": 0.0, "end": q(s.duration), "tonic": "A", "mode": "minor"}], chords=chords,
                    events=events, notes=notes, auto_events=["kick", "hats", "bass", "chords", "lead", "riser"])


# ------------------------------------------------------------------------------------------------------------- G2
def g2(out):
    s = Song("g2-ambient", "Ambient, no beat, with silences and crossfaded sections", 114.0, 102)
    rng = s.rng
    s.stem("pad", "pad", "Pad", False)
    s.stem("drone", "bass", "Drone", False)
    s.stem("bells", "melody", "Sparse bells", True)
    warm = [(k, 1.0 / k ** 2) for k in range(1, 9)]
    bright = [(k, 1.0 / k) for k in range(1, 11)]
    hollow = [(k, 1.0 / k) for k in (1, 3, 5, 7, 9)]
    glass = [(1, 1.0), (2, 0.5), (4, 0.4), (6, 0.2), (8, 0.15)]
    # (start, end, fade in, fade out, pad midis, drone midis, partials)
    A = ([50, 53, 57, 60, 64], [38, 50], warm)
    B = ([58, 62, 65, 69, 74], [34, 46], bright)
    C = ([52, 59, 62, 67], [40, 52], hollow)
    D = ([57, 61, 64, 68, 71], [33, 45], glass)
    blocks = [(0.0, 26.5, 3, 5, A), (21.5, 48.5, 5, 5, B), (43.5, 56.0, 5, 3, C), (60.5, 66.0, 2.5, 2.5, C),
              (69.5, 78.5, 3, 5, C), (73.5, 98.5, 5, 5, A), (93.5, 114.0, 5, 6, D)]
    for t0, t1, fi, fo, (pm, dm, parts) in blocks:
        pad_block(s, "pad", t0, t1, fi, fo, pm, parts, 0.30, (-7.0, 0.0, 7.0), rng, pan=-0.15)
        pad_block(s, "drone", t0, t1, fi, fo, dm, [(1, 1.0), (2, 0.6), (4, 0.3)], 0.32, (-4.0, 4.0), rng)

    def bells(t0, t1, midis):
        t = t0
        while True:
            t += float(rng.choice([0.9, 1.3, 1.7, 2.6, 3.4, 4.4, 6.4]))
            if t > t1:
                return
            m = int(rng.choice(midis))
            s.add("bells", t, synth(mtof(m), 3.5, partials=((1, 1.0), (2, 0.4), (3, 0.2)), attack=0.002,
                                    release=0.3, tau=1.1, amp=0.3), gain=0.5 + 0.5 * rng.random(),
                  pan=float(rng.uniform(-0.6, 0.6)))

    bells(3.0, 20.5, [62, 65, 67, 69, 72, 74, 77])
    bells(26.0, 41.0, [70, 72, 74, 77, 79, 82])
    bells(79.0, 93.0, [62, 65, 67, 69, 72, 74, 77])
    bells(99.0, 109.0, [69, 71, 73, 76, 78, 81])
    secs = sections_json([(0, 24, "dawn", "A"), (24, 46, "bright", "B"), (46, 76, "hollow", "C"),
                          (76, 96, "dawn", "A"), (96, 114, "glass", "D")])
    keys = [{"start": 0.0, "end": 24.0, "tonic": "D", "mode": "minor"},
            {"start": 24.0, "end": 46.0, "tonic": "A#", "mode": "major"},
            {"start": 46.0, "end": 76.0, "tonic": "E", "mode": "minor"},
            {"start": 76.0, "end": 96.0, "tonic": "D", "mode": "minor"},
            {"start": 96.0, "end": 114.0, "tonic": "A", "mode": "major"}]
    chords = [(0, 24, "D:min"), (24, 46, "A#:maj"), (46, 56, "E:min"), (60.5, 66, "E:min"), (69.5, 76, "E:min"),
              (76, 96, "D:min"), (96, 114, "A:maj")]
    chords = [{"start": q(a), "end": q(b), "label": lab} for a, b, lab in chords]
    events = [ev("silence", 56.0, 60.5, ["pad", "drone", "bells"]), ev("silence", 66.0, 69.5, ["pad", "drone", "bells"])]
    notes = ["No drums, no beat: tempo, beats and downbeats are empty because the song has none.",
             "Five sections. A boundary is the MIDPOINT of a 5 s equal-power crossfade of pad and drone (fade length 5 s); "
             "the first section fades in over 3 s and the last fades out over 6 s. Section 'dawn' returns (group A, "
             "occurrence 1).",
             "Two total silences of 4.5 s and 3.5 s inside the hollow section: every stem is exactly zero there.",
             "Pad and drone are slow swells and are left out of `onsets`; bells are plucked single notes at irregular "
             "intervals and are listed. Chords are the pad's triad (its voicing carries ninths and sevenths)."]
    return s.finish(out, tempo=[], meter=[], beats=[], downbeats=[], sections=secs, keys=keys, chords=chords,
                    events=events, notes=notes)


# ------------------------------------------------------------------------------------------------------------- G3
def g3(out):
    bar = 2.0
    e = bar / 7.0
    NB = 48
    s = Song("g3-seven-eight", "Seven-eight, grouped 2+2+3", NB * bar, 103)
    rng = s.rng
    for k, r, lab, on in [("kick", "drums", "Kick", True), ("snare", "drums", "Snare", True),
                          ("hats", "drums", "Hats", True), ("bass", "bass", "Bass", True),
                          ("keys", "harmony", "Arpeggio keys", True), ("pad", "pad", "Pad", False)]:
        s.stem(k, r, lab, on)

    def T(b, k):
        return b * bar + k * e

    prog = [(4, "min7"), (9, "min7"), (11, "dom7"), (4, "min7")]     # Em Am B Em
    present = {"kick": list(range(2, 20)) + list(range(28, 44)), "snare": list(range(4, 20)) + list(range(28, 44)),
               "hats": list(range(0, 20)) + list(range(28, 44)), "bass": list(range(0, 20)) + list(range(28, 44)),
               "keys": list(range(4, 48)), "pad": list(range(0, 48))}
    for b in present["kick"]:
        s.add("kick", T(b, 0), mf.kick(0.95), gain=0.95)
        s.add("kick", T(b, 4), mf.kick(0.9), gain=0.85 + 0.1 * rng.random())
        if rng.random() < 0.5:
            s.add("kick", T(b, 2), mf.kick(0.6), gain=0.6)
    for b in present["snare"]:
        s.add("snare", T(b, 2), mf.snare(rng, 0.5), gain=0.9, pan=0.1)
        s.add("snare", T(b, 5), mf.snare(rng, 0.5), gain=0.8 + 0.15 * rng.random(), pan=0.1)
    for b in present["hats"]:
        for k in range(7):
            accent = k in (0, 2, 4)
            s.add("hats", T(b, k), closed_hat(rng), gain=(0.9 if accent else 0.5) * (0.85 + 0.15 * rng.random()),
                  pan=0.3)
            if rng.random() < 0.35:
                s.add("hats", T(b, k + 0.5), closed_hat(rng, 0.2), gain=0.4, pan=0.3)
    for b in present["bass"]:
        pc, _ = prog[b % 4]
        root = 33 + ((pc - 33) % 12)
        fifth = root + 7
        seq = [(0, root, 1.0), (2, fifth if b % 2 else root + 12, 0.8), (4, root, 0.95), (6, root + 3 if pc != 11 else root + 4, 0.8)]
        notes = [(T(b, k), 1.7 * e, m, v) for k, m, v in seq]
        for t, d, m, v in gated(notes):
            s.add("bass", t, synth(mtof(m), d, partials=((1, 1.0), (2, 0.6), (3, 0.3)), attack=0.002, release=0.02,
                                   amp=0.55), gain=v)
    for b in present["keys"]:
        pc, qual = prog[b % 4]
        mids = voicing(pc, qual, low=60)
        notes = []
        cyc = [0, 1, 2, 1, 2, 3, 2]
        for k in range(7):
            v = 1.0 if k in (0, 2, 4) else 0.6
            notes.append((T(b, k), 1.8 * e, mids[cyc[k] % len(mids)] + (12 if k == 6 else 0), v * (0.9 + 0.1 * rng.random())))
        for t, d, m, v in gated(notes):
            s.add("keys", t, pluck(mtof(m), d, amp=0.3, tau=0.22, detune=(-5.0, 5.0)), gain=v, pan=-0.2)
    for b in present["pad"]:
        pc, qual = prog[b % 4]
        pad_block(s, "pad", max(0.0, T(b, 0) - 0.25), min(s.duration, T(b + 1, 0) + 0.25), 0.0 if b == 0 else 0.25,
                  0.0 if b == NB - 1 else 0.25, voicing(pc, qual, low=48), [(1, 1.0), (2, 0.4), (3, 0.2)], 0.18,
                  (-6.0, 6.0), rng, pan=0.1)
    beats, downs = beat_lists([T(b, k) for b in range(NB) for k in range(7)], 7)
    chords = [{"start": q(T(b, 0)), "end": q(T(b + 1, 0)), "label": chord_label(*prog[b % 4])} for b in range(NB)]
    secs = sections_json([(0, T(4, 0), "intro", "A"), (T(4, 0), T(20, 0), "verse", "B"),
                          (T(20, 0), T(28, 0), "bridge", "C"), (T(28, 0), T(44, 0), "verse", "B"),
                          (T(44, 0), s.duration, "outro", "D")])
    notes = ["7/8 grouped 2+2+3: meter beatsPerBar 7, beatUnit 8. `beats` lists the EIGHTH-NOTE pulse (seven per bar), "
             "and tempo bpm is that pulse: 210 eighth notes per minute, so a bar is exactly 2.0 s. Downbeats are every "
             "seventh pulse.",
             "Kick falls on pulses 0 and 4 (and sometimes 2), snare on 2 and 5, hat accents on 0, 2, 4: the groups "
             "start at pulses 0, 2 and 4.",
             "Key E minor (chords Em Am B Em, labelled by triad). The pad is a slow swell and has no onsets."]
    return s.finish(out, tempo=tempo_const(210.0, s.duration), meter=[{"start": 0.0, "beatsPerBar": 7, "beatUnit": 8}],
                    beats=beats, downbeats=downs, sections=secs,
                    keys=[{"start": 0.0, "end": q(s.duration), "tonic": "E", "mode": "minor"}], chords=chords,
                    events=[ev("break", T(20, 0), T(28, 0), ["kick", "snare", "hats", "bass"])], notes=notes,
                    auto_events=["kick", "snare", "hats", "bass", "keys"])


# ------------------------------------------------------------------------------------------------------------- G4
def g4(out):
    bar = 2.4
    NB = 30
    s = Song("g4-polyrhythm", "Three against four", NB * bar, 104)
    rng = s.rng
    s.stem("four", "melody", "Four (marimba)", True)
    s.stem("three", "drums", "Three (toms)", True)
    s.stem("pad", "pad", "Pad", False)
    prog = [(2, "min7"), (10, "maj7"), (7, "min7"), (9, "dom7")]    # Dm Bb Gm A
    four_bars = list(range(0, 20)) + list(range(26, 30))
    three_bars = list(range(4, 26)) + list(range(26, 30))
    for b in four_bars:
        pc, qual = prog[(b // 2) % 4]
        mids = voicing(pc, qual, low=72)
        order = [0, 1, 2, 3] if b % 2 == 0 else [3, 2, 1, 0]
        for i in range(4):
            v = (1.0 if i == 0 else 0.7) * (0.9 + 0.1 * rng.random())
            s.add("four", b * bar + i * 0.6, synth(mtof(mids[order[i]]), 0.5, partials=((1, 1.0), (4, 0.3)),
                                                    attack=0.002, release=0.05, tau=0.12, amp=0.35), gain=v, pan=0.35)
    hz = [146.83, 110.0, 174.61]
    for b in three_bars:
        for i in range(3):
            v = [1.0, 0.7, 0.85][i] * (0.9 + 0.1 * rng.random())
            s.add("three", b * bar + i * 0.8, tom(hz[i]), gain=v, pan=-0.35)
    for j in range(NB // 2):
        pc, qual = prog[j % 4]
        t0, t1 = j * 2 * bar, (j + 1) * 2 * bar
        pad_block(s, "pad", max(0.0, t0 - 0.3), min(s.duration, t1 + 0.3), 0.0 if j == 0 else 0.6,
                  0.0 if j == NB // 2 - 1 else 0.6, voicing(pc, qual, low=50), [(1, 1.0), (2, 0.35), (3, 0.15)], 0.2,
                  (-6.0, 6.0), rng)
    beats, downs = beat_lists([i * 0.6 for i in range(NB * 4)], 4)
    chords = [{"start": q(j * 2 * bar), "end": q((j + 1) * 2 * bar), "label": chord_label(*prog[j % 4])}
              for j in range(NB // 2)]
    secs = sections_json([(0, 4 * bar, "four and pad", "A"), (4 * bar, 20 * bar, "three against four", "B"),
                          (20 * bar, 26 * bar, "three and pad", "C"), (26 * bar, s.duration, "three against four", "B")])
    rel = [{"a": "four", "b": "three", "type": "same grid", "start": q(4 * bar), "end": q(20 * bar)},
           {"a": "four", "b": "three", "type": "same grid", "start": q(26 * bar), "end": q(s.duration)}]
    notes = ["100 BPM, 4/4, bar 2.4 s. `beats` lists the quarter-note pulse that the FOUR stem plays (four per bar); the "
             "grid continues, unplayed by it, while the four stem rests (bars 21-26).",
             "The THREE stem plays three evenly spaced tom hits across the same bar (every 0.8 s): the two stems meet "
             "only on the downbeat.",
             "Relation type is 'same grid', not 'unrelated': both stems sit exactly on one subdivision of the shared "
             "bar (twelve per bar) and meet every bar, which is a real shared grid, though neither follows the other "
             "(no lag exists, so lagMs is omitted). 'unrelated' would deny the common bar. FORMAT.md has no way to say "
             "'a deliberate polyrhythm of 3:4' apart from the decoy meaning of 'same grid'.",
             "Key D minor (pad Dm Bb Gm A, labelled by triad). The pad is a slow swell and has no onsets."]
    return s.finish(out, tempo=tempo_const(100.0, s.duration), meter=[{"start": 0.0, "beatsPerBar": 4, "beatUnit": 4}],
                    beats=beats, downbeats=downs, sections=secs,
                    keys=[{"start": 0.0, "end": q(s.duration), "tonic": "D", "mode": "minor"}], chords=chords,
                    events=[], relations=rel, notes=notes, auto_events=["four", "three"])


# ------------------------------------------------------------------------------------------------------------- G5
def g5(out):
    t0 = 24.0
    Tm = 60.0 / 1.9
    B0, B1, NBT = 40.0, 100.0, 164

    def bt(b):
        if b <= B0:
            return b * 0.6
        if b <= B1:
            c, a = 100.0 / 60.0, 0.5 * (28.0 / 60.0) / Tm
            return t0 + (-c + math.sqrt(c * c + 4 * a * (b - B0))) / (2 * a)
        return t0 + Tm + (b - B1) * 60.0 / 128.0

    t1 = bt(B1)
    dur = bt(NBT)
    s = Song("g5-ramp", "Tempo ramp 100 to 128 BPM and a key change", dur, 105)
    rng = s.rng
    for k, r, lab, on in [("kick", "drums", "Kick", True), ("hats", "drums", "Hats", True),
                          ("bass", "bass", "Bass", True), ("chords", "harmony", "Chords", True),
                          ("lead", "melody", "Lead", True)]:
        s.stem(k, r, lab, on)
    progA = [(0, "maj7"), (9, "min7"), (5, "maj7"), (7, "dom7")]       # C Am F G
    progB = [(3, "maj7"), (0, "min7"), (8, "maj7"), (10, "dom7")]      # Eb Cm Ab Bb
    scaleA, scaleB = {0, 2, 4, 5, 7, 9, 11}, {3, 5, 7, 8, 10, 0, 2}

    def chord(bar):
        return progA[bar % 4] if bar < 25 else progB[(bar - 25) % 4]

    for b in range(NBT):
        s.add("kick", bt(b), mf.kick(0.95), gain=0.9 + 0.1 * rng.random())
        s.add("hats", bt(b + 0.5), open_hat(rng), gain=0.8 + 0.2 * rng.random(), pan=0.3)
        s.add("hats", bt(b), closed_hat(rng), gain=0.45, pan=0.3)
        for off in (0.25, 0.75):
            if rng.random() < 0.45:
                s.add("hats", bt(b + off), closed_hat(rng, 0.25), gain=0.4, pan=0.3)
    prev = 72
    for bar in range(NBT // 4):
        pc, qual = chord(bar)
        b0 = bar * 4
        root = 36 + ((pc - 36) % 12)
        notes = [(bt(b0 + p), bt(b0 + p + 0.35) - bt(b0 + p), root + (12 if p == 3.5 and bar % 2 else 0), v)
                 for p, v in ((0.5, 1.0), (1.5, 0.9), (2.5, 1.0), (3.5, 0.85))]
        for t, d, m, v in gated(notes):
            s.add("bass", t, synth(mtof(m), d, partials=((1, 1.0), (2, 0.6), (3, 0.3)), attack=0.002, release=0.02,
                                   amp=0.55), gain=v)
        mids = voicing(pc, qual, low=55, invert=bar % 3)
        for p in ([0, 1.5, 3] if bar % 2 == 0 else [0, 1.5, 2.5, 3.5]):
            d = bt(b0 + p + 0.4) - bt(b0 + p)
            s.add("chords", bt(b0 + p), stab(mids, dur=max(0.1, d), amp=0.1), gain=0.7 + 0.3 * rng.random(), pan=-0.2)
        scale = scaleA if bar < 25 else scaleB
        cp = chord_pcs(pc, "min" if qual.startswith("min") else "maj")
        tmpl = [[0, 1, 1.5, 2.5, 3], [0, 0.5, 1, 2, 3, 3.5], [0, 1.5, 2, 3]][int(rng.integers(3))]
        notes = []
        for i, p in enumerate(tmpl):
            nxt = tmpl[i + 1] if i + 1 < len(tmpl) else 4.0
            prev = pick_note(rng, prev, scale, cp, 67, 84)
            notes.append((bt(b0 + p), bt(b0 + nxt) - bt(b0 + p), prev, 0.75 + 0.25 * rng.random()))
        for t, d, m, v in gated(notes):
            s.add("lead", t, synth(mtof(m), d, partials=SQUARE, attack=0.003, release=0.02, amp=0.2,
                                   detune=(-9.0, 9.0)), gain=v, pan=0.15)
    beats, downs = beat_lists([bt(b) for b in range(NBT)], 4)
    chords = [{"start": q(bt(4 * bar)), "end": q(bt(4 * bar + 4)), "label": chord_label(*chord(bar))}
              for bar in range(NBT // 4)]
    secs = sections_json([(0, t0, "steady slow", "A"), (t0, t1, "ramp", "B"), (t1, dur, "steady fast", "C")])
    tempo = [{"start": 0.0, "end": q(t0), "bpm": 100.0, "bpmEnd": 100.0},
             {"start": q(t0), "end": q(t1), "bpm": 100.0, "bpmEnd": 128.0},
             {"start": q(t1), "end": q(dur), "bpm": 128.0, "bpmEnd": 128.0}]
    keys = [{"start": 0.0, "end": q(t1), "tonic": "C", "mode": "major"},
            {"start": q(t1), "end": q(dur), "tonic": "D#", "mode": "major"}]
    notes = ["Tempo is 100 BPM until %.4f s, rises linearly in BPM to 128 at %.4f s (60 beats, 15 bars), then holds "
             "128." % (t0, t1),
             "The key changes from C major to E-flat major (written D#, the enum has no flats) at %.4f s, a downbeat, "
             "the instant the ramp ends." % t1,
             "Chords are labelled by triad (Cmaj7 as C:maj and so on); the loop restarts at the key change."]
    return s.finish(out, tempo=tempo, meter=[{"start": 0.0, "beatsPerBar": 4, "beatUnit": 4}], beats=beats,
                    downbeats=downs, sections=secs, keys=keys, chords=chords, events=[], notes=notes)


# ------------------------------------------------------------------------------------------------------------- G6
def g6(out):
    bpm = 96.0
    spb = 60.0 / bpm
    step = spb / 4
    NB = 32
    s = Song("g6-relations", "Who relates to whom", NB * 4 * spb, 106)
    rng = s.rng
    for k, r, lab, on in [("kick", "drums", "Kick (irregular)", True), ("bass", "bass", "Bass", True),
                          ("call", "melody", "Call", True), ("answer", "melody", "Answer", True),
                          ("shaker", "drums", "Shaker", True), ("tick", "drums", "Tick", True),
                          ("blips", "fx", "Blips", True), ("pad", "pad", "Pad", False)]:
        s.stem(k, r, lab, on)

    def off_grid(t):
        ph = t % step
        return min(ph, step - ph) > 0.015

    kicks, t = [], 2.0
    while True:
        dt = float(rng.uniform(0.32, 1.25))
        if not off_grid(t + dt):
            continue
        t += dt
        if t > 76.0:
            break
        kicks.append(int(round(t * RATE)))
    bass_notes = []
    for ks in kicks:
        s.add("kick", ks / RATE, mf.kick(0.95), gain=0.85 + 0.15 * rng.random())
        if rng.random() < 0.85:
            bass_notes.append(((ks + 960) / RATE, 0.2, int(rng.choice([31, 31, 31, 34, 36, 38, 29]))))
    kt = np.array(kicks) / RATE
    extra = 0
    while extra < 8:
        te = float(rng.uniform(3.0, 74.0))
        if np.min(np.abs(kt - te)) > 0.1 and off_grid(te):
            bass_notes.append((te, 0.2, int(rng.choice([31, 34, 36]))))
            extra += 1
    bass_notes.sort()
    for t, d, m in gated([(a, b, c) for a, b, c in bass_notes]):
        s.add("bass", t, synth(mtof(m), d, partials=((1, 1.0), (2, 0.6), (3, 0.3)), attack=0.002, release=0.02,
                               amp=0.55))
    gm_pent = [55, 58, 60, 62, 65]
    phrase = 5.0
    prev_c, prev_a = 72, 60
    for i in range(10):
        t0 = 10.0 + i * phrase
        call = i % 2 == 0
        pos = sorted(set([0] + [int(x) for x in rng.integers(0, 14, size=int(rng.integers(5, 8)))]))
        notes = []
        for j, p in enumerate(pos):
            lo, hi = (67, 79) if call else (55, 67)
            cand = [m + 12 * o for m in gm_pent for o in range(0, 7) if lo <= m + 12 * o <= hi]
            prev = prev_c if call else prev_a
            nxt = min(cand, key=lambda m: abs(m - prev) + float(rng.random()) * 5)
            if call:
                prev_c = nxt
            else:
                prev_a = nxt
            notes.append((t0 + p * spb / 2, min(0.6, spb * 1.5), nxt, 0.75 + 0.25 * rng.random()))
        for t, d, m, v in gated(notes):
            if call:
                s.add("call", t, pluck(mtof(m), d, amp=0.32, tau=0.2), gain=v, pan=0.3, onset=True)
            else:
                s.add("answer", t, synth(mtof(m), d, partials=SQUARE, attack=0.003, release=0.03, tau=0.35, amp=0.28),
                      gain=v, pan=-0.3, onset=True)

    def pattern(code):
        r = s.sub_rng(code)
        hits, misses = [], 0
        for k in range(int(60.0 / step)):
            if misses >= 5 or r.random() < 0.5:
                hits.append(k)
                misses = 0
            else:
                misses += 1
        return hits, r

    ph, rs = pattern(1)
    pt, rt = pattern(2)
    for k in ph:
        s.add("shaker", 10.0 + k * step, mf.hat(rs, 0.3), gain=0.5 + 0.5 * rs.random(), pan=-0.4)
    for k in pt:
        s.add("tick", 10.0 + k * step, synth(6500.0, 0.03, attack=0.001, release=0.01, tau=0.008, amp=0.4),
              gain=0.5 + 0.5 * rt.random(), pan=0.4)
    rb = s.sub_rng(3)
    t = 12.0
    while True:
        t += float(rb.choice([0.8, 1.1, 1.5, 2.7, 3.3])) + float(rb.uniform(-0.1, 0.1))
        if t > 68.0:
            break
        if off_grid(t):
            s.add("blips", t, synth(float(rb.choice([2600.0, 3100.0, 3700.0])), 0.15, attack=0.001, release=0.01,
                                    tau=0.04, amp=0.3), pan=float(rb.uniform(-0.7, 0.7)))
    prog = [(7, "min7"), (3, "maj7"), (0, "min7"), (2, "dom7")]     # Gm Eb Cm D
    for j in range(16):
        pc, qual = prog[j % 4]
        t0, t1 = j * 5.0, (j + 1) * 5.0
        pad_block(s, "pad", max(0.0, t0 - 0.3), min(s.duration, t1 + 0.3), 0.0 if j == 0 else 0.6,
                  0.0 if j == 15 else 0.6, voicing(pc, qual, low=50), [(1, 1.0), (2, 0.35), (3, 0.15)], 0.2,
                  (-6.0, 6.0), rng)
    beats, downs = beat_lists([i * spb for i in range(NB * 4)], 4)
    chords = [{"start": q(j * 5.0), "end": q((j + 1) * 5.0), "label": chord_label(*prog[j % 4])} for j in range(16)]
    secs = sections_json([(0, 10, "intro", "A"), (10, 60, "conversation", "B"), (60, s.duration, "outro", "C")])
    rel = [{"a": "kick", "b": "bass", "type": "together", "lagMs": 20, "start": 2.0, "end": 76.0},
           {"a": "call", "b": "answer", "type": "alternating", "lagMs": 5000, "start": 10.0, "end": 60.0},
           {"a": "shaker", "b": "tick", "type": "same grid", "start": 10.0, "end": 70.0},
           {"a": "blips", "b": "shaker", "type": "unrelated", "start": 12.0, "end": 70.0}]
    notes = ["96 BPM, 4/4, sixteenth = 0.15625 s. Key G minor.",
             "kick->bass: the kick hits at irregular times (none within 15 ms of the sixteenth grid); the bass follows "
             "the kick by exactly 20 ms (960 samples) on 85% of kick hits, plus 8 bass notes that follow nothing. So "
             "the bass is explained by the kick, not by the grid.",
             "call/answer: two-bar (5 s) phrases alternate, call first at 10 s; lagMs is 5000, the time from a call "
             "phrase's start to the answer's start.",
             "DECOY shaker/tick: two busy stems whose patterns were drawn independently (each sixteenth with p 0.5, "
             "no run of more than five misses). They share only the grid: relation 'same grid', no lag.",
             "blips/shaker: sparse pings at random off-grid times, plainly unrelated to anything. Pad is a slow swell "
             "with no onsets."]
    return s.finish(out, tempo=tempo_const(bpm, s.duration), meter=[{"start": 0.0, "beatsPerBar": 4, "beatUnit": 4}],
                    beats=beats, downbeats=downs, sections=secs,
                    keys=[{"start": 0.0, "end": q(s.duration), "tonic": "G", "mode": "minor"}], chords=chords,
                    events=[], relations=rel, notes=notes)


# ------------------------------------------------------------------------------------------------------------- G7
def g7(out):
    bar = 2.0
    step = bar / 16
    NB = 40
    s = Song("g7-two-choruses", "Verse, chorus, verse, chorus (one added layer)", NB * bar, 107)
    for k, r, lab, on in [("drums", "drums", "Drums", True), ("bass", "bass", "Bass", True),
                          ("chords", "harmony", "Chords", True), ("lead", "melody", "Lead", True),
                          ("strings", "pad", "Strings", False)]:
        s.stem(k, r, lab, on)
    VERSE = [(7, "maj"), (4, "min"), (0, "maj"), (2, "maj")]       # G Em C D
    CHORUS = [(0, "maj"), (7, "maj"), (2, "maj"), (4, "min")]      # C G D Em
    scale = {7, 9, 11, 0, 2, 4, 6}

    def T(b, st):
        return b * bar + st * step

    def arp(b0, nb, prog, rng, vel):
        for i in range(nb):
            pc, qual = prog[i % 4]
            mids = voicing(pc, qual, low=55)
            cyc = [0, 1, 2, 1, 0, 1, 2, 1]
            notes = [(T(b0 + i, 2 * k), 1.8 * 2 * step, mids[cyc[k]] + (12 if k == 3 else 0),
                      vel * (0.7 + 0.3 * rng.random())) for k in range(8)]
            for t, d, m, v in gated(notes):
                s.add("chords", t, pluck(mtof(m), d, amp=0.3, tau=0.3, detune=(-5.0, 5.0)), gain=v, pan=-0.2)

    def play(kind, b0, with_strings):
        rng = s.sub_rng(1 if kind == "verse" else 2)
        prog = VERSE if kind == "verse" else CHORUS
        if kind == "verse":
            arp(b0, 8, prog, rng, 0.8)
        prev = 64 if kind == "verse" else 76
        bass_all, lead_all = [], []
        for i in range(8):
            b = b0 + i
            pc, qual = prog[i % 4]
            root = 31 + ((pc - 31) % 12)
            cp = chord_pcs(pc, qual)
            if kind == "verse":
                for st, v in ((0, 1.0), (8, 0.9)):
                    s.add("drums", T(b, st), mf.kick(0.9), gain=v)
                for st in (4, 12):
                    s.add("drums", T(b, st), clap(rng, 0.35), gain=0.8, pan=0.1)
                for st in range(0, 16, 2):
                    s.add("drums", T(b, st), closed_hat(rng, 0.25), gain=0.5 + 0.3 * rng.random(), pan=0.3)
                notes = [(T(b, 0), 6 * step, root, 1.0), (T(b, 8), 6 * step, root, 0.9)]
                if rng.random() < 0.5:
                    notes.append((T(b, 12), 3 * step, root + 7, 0.8))
                lead_pat = [0, 6] if rng.random() < 0.5 else [0, 8]
                lead_notes = []
                for st in lead_pat:
                    prev = pick_note(rng, prev, scale, cp, 57, 69, reach=4)
                    lead_notes.append((T(b, st), 7 * step, prev, 0.7 + 0.2 * rng.random()))
            else:
                for st in (0, 4, 8, 12):
                    s.add("drums", T(b, st), mf.kick(0.95), gain=0.95)
                for st in (4, 12):
                    s.add("drums", T(b, st), clap(rng, 0.45), gain=0.9, pan=0.1)
                for st in range(16):
                    if st == 14:
                        s.add("drums", T(b, st), open_hat(rng), gain=0.8, pan=0.3)
                    else:
                        s.add("drums", T(b, st), closed_hat(rng, 0.32), gain=(0.7 if st % 2 else 0.9) * (0.8 + 0.2 * rng.random()), pan=0.3)
                notes = [(T(b, st), 1.7 * 2 * step, root + (12 if (st // 2) % 2 else 0), 0.9 + 0.1 * rng.random())
                         for st in range(0, 16, 2)]
                for st in (0, 3, 6, 10, 12):
                    s.add("chords", T(b, st), stab(voicing(pc, qual, low=57), amp=0.08), gain=0.6 + 0.3 * rng.random(), pan=-0.3)
                lead_notes = []
                for st, ln in ((0, 3), (3, 3), (6, 4), (10, 2), (12, 4)):
                    prev = pick_note(rng, prev, scale, cp, 69, 84)
                    lead_notes.append((T(b, st), ln * step, prev, 0.8 + 0.2 * rng.random()))
            bass_all += sorted(notes)
            lead_all += lead_notes
            if with_strings:
                for m in voicing(pc, qual, low=60):
                    s.add("strings", T(b, 0), synth(mtof(m), bar, partials=((1, 1.0), (2, 0.5), (3, 0.33), (4, 0.25)),
                                                    attack=0.5, release=0.5, amp=0.1, detune=(-10.0, 0.0, 10.0),
                                                    phases=[0.3, 1.1, 2.0, 0.7, 4.0, 5.2]), pan=0.0)
        end = T(b0 + 8, 0)
        for t, d, m, v in gated(sorted(bass_all), until=end):
            s.add("bass", t, synth(mtof(m), d, partials=((1, 1.0), (2, 0.6), (3, 0.3)), attack=0.002, release=0.02,
                                   amp=0.55), gain=v)
        for t, d, m, v in gated(sorted(lead_all), until=end):
            s.add("lead", t, synth(mtof(m), d, partials=SQUARE, attack=0.003, release=0.02, amp=0.2,
                                   detune=(-9.0, 9.0)), gain=v, pan=0.15)

    arp(0, 4, VERSE, s.sub_rng(3), 0.7)
    play("verse", 4, False)
    play("chorus", 12, False)
    play("verse", 20, False)
    play("chorus", 28, True)
    arp(36, 4, CHORUS, s.sub_rng(4), 0.7)
    beats, downs = beat_lists([i * 0.5 for i in range(NB * 4)], 4)
    progs = [VERSE] * 1 + [VERSE] * 2 + [CHORUS] * 2 + [VERSE] * 2 + [CHORUS] * 2 + [CHORUS]
    chords = []
    for b in range(NB):
        prog = VERSE if (b < 12 or 20 <= b < 28) else CHORUS
        chords.append({"start": q(T(b, 0)), "end": q(T(b + 1, 0)), "label": chord_label(*prog[b % 4])})
    secs = sections_json([(0, T(4, 0), "intro", "A"), (T(4, 0), T(12, 0), "verse", "B"),
                          (T(12, 0), T(20, 0), "chorus", "C"), (T(20, 0), T(28, 0), "verse", "B"),
                          (T(28, 0), T(36, 0), "chorus", "C"), (T(36, 0), s.duration, "outro", "D")])
    notes = ["120 BPM, 4/4, key G major (verse G Em C D, chorus C G D Em; chords labelled by triad). Every grid point "
             "is a whole number of samples.",
             "Chorus 2 is chorus 1 plus ONE added stem, strings, and nothing else: every other stem is sample-identical "
             "in the two chorus spans (group C, occurrence 0 and 1). Verse 2 is identical to verse 1 (group B).",
             "Strings are slow swells with no onsets; their entrance and exit are events."]
    return s.finish(out, tempo=tempo_const(120.0, s.duration), meter=[{"start": 0.0, "beatsPerBar": 4, "beatUnit": 4}],
                    beats=beats, downbeats=downs, sections=secs,
                    keys=[{"start": 0.0, "end": q(s.duration), "tonic": "G", "mode": "major"}], chords=chords,
                    events=[], notes=notes, auto_events=["strings"])


# ------------------------------------------------------------------------------------------------------------- G8
def g8(out):
    bpm = 72.0
    bar = 4 * 60.0 / bpm
    step = bar / 16
    NB = 38
    s = Song("g8-traps", "Traps: a riser with no drop, noise bursts, a fade-out, a harmonic-only change", NB * bar, 108)
    rng = s.rng
    s.fade = (32 * bar, s.duration)
    for k, r, lab, on in [("kick", "drums", "Kick", True), ("snare", "drums", "Snare", True),
                          ("hats", "drums", "Hats", True), ("bass", "bass", "Bass", True),
                          ("arp", "melody", "Arpeggio", True), ("pad", "pad", "Pad", False),
                          ("riser", "fx", "Riser", False), ("noise", "fx", "Noise bursts (not hits)", True)]:
        s.stem(k, r, lab, on)

    def T(b, st):
        return b * bar + st * step

    progA = [(9, "min"), (2, "min"), (4, "maj"), (9, "min")]       # Am Dm E Am
    progB = [(3, "maj"), (8, "maj"), (10, "maj"), (3, "maj")]      # Eb Ab Bb Eb

    def chord(b):
        return progA[b % 4] if b < 12 else progB[(b - 12) % 4]

    for b in range(4, 38):
        for st in (0, 4, 8, 12):
            s.add("kick", T(b, st), mf.kick(0.95), gain=0.92)
        for st in (4, 12):
            s.add("snare", T(b, st), mf.snare(rng, 0.45), gain=0.85, pan=0.1)
    for b in range(0, 38):
        for st in range(16):
            v = (0.55 if b < 4 else 1.0)
            if st % 2 == 0:
                s.add("hats", T(b, st), closed_hat(rng), gain=v * (0.7 if st % 4 == 0 else 0.5) * (0.9 + 0.1 * rng.random()), pan=0.3)
            elif (st // 2 + b) % 5 != 0:      # a fixed ghost pattern (not random), so loudness is steady
                s.add("hats", T(b, st), closed_hat(rng, 0.22), gain=v * (0.4 + 0.2 * rng.random()), pan=0.3)
    vel8 = [1.0, 0.55, 0.8, 0.55, 0.95, 0.55, 0.8, 0.55]
    bass_all, arp_all = [], []
    for b in range(4, 38):
        pc, qual = chord(b)
        root = 33 + ((pc - 33) % 12)
        bass_all += [(T(b, st), 4 * step, root, v) for st, v in ((0, 1.0), (6, 0.8), (8, 0.9), (14, 0.8))]
        mids = voicing(pc, qual, low=57)
        mids = mids + [mids[0] + 12]
        cyc = [0, 1, 2, 3, 2, 1, 2, 1]
        arp_all += [(T(b, 2 * k), 3.6 * step, mids[cyc[k]], vel8[k]) for k in range(8)]
    for t, d, m, v in gated(bass_all, until=s.duration):
        s.add("bass", t, synth(mtof(m), d, partials=((1, 1.0), (2, 0.6), (3, 0.3)), attack=0.002, release=0.02,
                               amp=0.5), gain=v)
    for t, d, m, v in gated(arp_all, until=s.duration):
        s.add("arp", t, pluck(mtof(m), d, amp=0.32, tau=0.25, partials=((1, 1.0), (2, 0.3))), gain=v, pan=-0.2)
    for b in range(0, 38):
        pc, qual = chord(b)
        mids = voicing(pc, qual, low=50)
        mids = mids + [mids[0] + 12]
        pad_block(s, "pad", max(0.0, T(b, 0) - 0.3), min(s.duration, T(b + 1, 0) + 0.3), 0.0 if b == 0 else 0.3,
                  0.0 if b == NB - 1 else 0.3, mids, [(1, 1.0), (2, 0.4)], 0.2, (-6.0, 6.0), rng)
    dur = 4 * bar
    t = tt(dur)
    p = t / dur
    f = 150.0 * (20.0 ** p)
    nz = rng.standard_normal(len(t))
    nz = (1 - p) * nz + p * np.concatenate([[0.0], np.diff(nz)])
    seg = (0.5 * np.sin(2 * np.pi * np.cumsum(f) / RATE) + 0.3 * nz) * (p ** 2) * 0.6
    s.add("riser", T(20, 0), mf._fade_tail(seg, 0.005))
    for tg in (18.0, 22.5, 60.0, 84.0, 91.5, 97.0, 101.5):
        d = 1.6
        x = mf.band_noise(rng, d, 2000, 9000, 0.2, 1.0 / RATE)
        x = x * np.sin(np.pi * tt(d) / d) ** 2
        s.add("noise", tg, x, pan=float(rng.uniform(-0.6, 0.6)), onset=False)
    beats, downs = beat_lists([i * 60.0 / bpm for i in range(NB * 4)], 4)
    chords = [{"start": q(T(b, 0)), "end": q(T(b + 1, 0)), "label": chord_label(*chord(b))} for b in range(NB)]
    secs = sections_json([(0, T(4, 0), "intro", "A"), (T(4, 0), T(12, 0), "groove", "B"),
                          (T(12, 0), T(20, 0), "groove changed", "C"), (T(20, 0), T(24, 0), "riser", "D"),
                          (T(24, 0), T(32, 0), "groove changed", "C"), (T(32, 0), s.duration, "fade out", "E")])
    keys = [{"start": 0.0, "end": q(T(12, 0)), "tonic": "A", "mode": "minor"},
            {"start": q(T(12, 0)), "end": q(s.duration), "tonic": "D#", "mode": "major"}]
    events = [ev("build", T(20, 0), T(24, 0), ["riser"], ambiguous=True)]
    notes = ["72 BPM, 4/4: kick on every beat, snare on 2 and 4, hats busy at eighths and sixteenths, so a detector "
             "may be tempted by 144 or 36. Truth is 72.",
             "The riser (bars 21-24) rises for four bars and ends abruptly into NOTHING: the groove under it never "
             "changes and no drop occurs, so there is no `drop` event. It is a `build` marked ambiguous TRUE: it has the "
             "shape of a build, but a rise with no release is not one under a payoff definition, so neither a hit nor "
             "a miss should count; a `drop` reported after it is a false alarm.",
             "`noise` holds seven gusts (1.6 s, smooth swell in and out): energy bursts that are not hits, so its "
             "onsets list is empty and means 'known to be none'.",
             "Bar 13 (%.3f s) changes harmony only (A minor loop to E-flat major loop; E-flat is written D#): same "
             "rhythm, same velocities, same instruments and note count, equal-amplitude voices, so loudness and "
             "density hold within 0.5 dB around it, measured over equal whole bars (test_generate.py does this). No gusts sit within 4 bars of it." % T(12, 0),
             "The last 6 bars are a %.1f s linear fade-out of every stem to silence at the end." % (s.duration - T(32, 0))]
    return s.finish(out, tempo=tempo_const(bpm, s.duration), meter=[{"start": 0.0, "beatsPerBar": 4, "beatUnit": 4}],
                    beats=beats, downbeats=downs, sections=secs, keys=keys, chords=chords, events=events, notes=notes)


SONGS = {"g1-house": g1, "g2-ambient": g2, "g3-seven-eight": g3, "g4-polyrhythm": g4, "g5-ramp": g5,
         "g6-relations": g6, "g7-two-choruses": g7, "g8-traps": g8}


def selected(only):
    if not only:
        return list(SONGS)
    toks = [t.strip().lower() for t in only.split(",") if t.strip()]
    out = [sid for sid in SONGS if any(sid == t or sid.startswith(t + "-") for t in toks)]
    unknown = [t for t in toks if not any(sid == t or sid.startswith(t + "-") for sid in SONGS)]
    if unknown:
        raise SystemExit("unknown song(s): %s (known: %s)" % (", ".join(unknown), ", ".join(SONGS)))
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[1])
    ap.add_argument("--out", required=True)
    ap.add_argument("--only", default="")
    args = ap.parse_args(argv)
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    index = []
    for sid in selected(args.only):
        info = SONGS[sid](out)
        print("%-18s %7.2f s  peak %.3f" % (sid, info["durationSeconds"], info["peak"]), flush=True)
        index.append({"id": info["id"], "durationSeconds": info["durationSeconds"], "files": info["files"]})
    (out / "index.json").write_text(json.dumps({"format": "avgen-music-lab-songs", "version": 1, "songs": index},
                                               indent=1) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
