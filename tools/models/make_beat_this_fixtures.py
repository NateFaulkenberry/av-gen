#!/usr/bin/env python3
"""Writes tests/data/music/beat_this_fixtures.json: what the reference (CPJKU/beat_this and torchaudio) says about
GENERATED signals, so the C++ port can be held to it. Nothing here is recorded audio, and no weights are written.

  make_beat_this_fixtures.py --src <beat_this source> --ckpt-dir <dir holding final0.ckpt and small0.ckpt> --out FILE

Run with the venv of fetch_beat_this.py. The signals are defined twice, here and in tests/unit/test_beat_this.cpp, from
the same closed formulas (no random generator except a fixed integer one), so the arrays never need to be committed.
"""
import argparse
import json
import math
import sys

import numpy as np
import soxr
import torch
import torchaudio

RATE = 22050


def tones(n, rate):
    t = np.arange(n, dtype=np.float64) / rate
    x = 0.5 * np.sin(2 * math.pi * 440.0 * t) + 0.25 * np.sin(2 * math.pi * 3000.0 * t) + \
        0.1 * np.sin(2 * math.pi * 9000.5 * t)
    return x.astype(np.float32)


def resample_tones(n, rate):
    t = np.arange(n, dtype=np.float64) / rate
    x = 0.5 * np.sin(2 * math.pi * 1000.0 * t) + 0.3 * np.sin(2 * math.pi * 5000.3 * t) + \
        0.2 * np.sin(2 * math.pi * 9500.0 * t)
    return x.astype(np.float32)


def groove(seconds, bpm, beats_per_bar):
    """Kick on every beat (louder on the bar's first), a noise hat between beats. A fixed 32-bit LCG makes the noise."""
    n = int(seconds * RATE)
    x = np.zeros(n, dtype=np.float64)
    period = 60.0 / bpm
    state = 12345
    k = 0
    while k * period < seconds:
        amp = 1.0 if k % beats_per_bar == 0 else 0.7
        i0 = int(round(k * period * RATE))
        for j in range(min(int(0.25 * RATE), n - i0)):
            t = j / RATE
            x[i0 + j] += amp * 0.8 * math.sin(2 * math.pi * 60.0 * t) * math.exp(-t / 0.07)
            if k % beats_per_bar == 0:
                x[i0 + j] += 0.3 * math.sin(2 * math.pi * 220.0 * t) * math.exp(-t / 0.04)
        h0 = int(round((k + 0.5) * period * RATE))
        for j in range(min(int(0.1 * RATE), n - h0)):
            state = (state * 1664525 + 1013904223) & 0xFFFFFFFF
            t = j / RATE
            x[h0 + j] += 0.3 * (state / 2147483648.0 - 1.0) * math.exp(-t / 0.02)
        k += 1
    return x.astype(np.float32)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", required=True)
    ap.add_argument("--ckpt-dir", required=True)
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    sys.path.insert(0, a.src)
    from beat_this.inference import Audio2Beats
    from beat_this.preprocessing import LogMelSpect

    out = {"format": "avgen-beat-this-fixtures", "version": 1,
           "note": "reference values for generated signals; see tools/models/make_beat_this_fixtures.py"}
    # front end
    spect_fn = LogMelSpect()
    x = tones(3 * RATE, RATE)
    sp = spect_fn(torch.tensor(x)).numpy()
    rows = [0, 1, 2, 150, sp.shape[0] - 1]
    out["frontend"] = {"samples": 3 * RATE, "frames": int(sp.shape[0]), "rows": rows,
                       "values": [[float(v) for v in sp[r]] for r in rows], "sum": float(sp.sum(dtype=np.float64))}
    fb = torchaudio.functional.melscale_fbanks(513, 30.0, 11000.0, 128, RATE, None, "slaney").numpy()
    out["filterbank"] = {"columnSums": [float(v) for v in fb.sum(0)],
                         "peakBin": [int(v) for v in fb.argmax(0)]}
    # resampling (the reference resamples with soxr, float64)
    rs = {}
    for rate in (48000, 44100):
        y = resample_tones(2 * rate, rate)
        z = soxr.resample(y.astype(np.float64), rate, RATE)
        rs[str(rate)] = {"inSamples": int(len(y)), "outSamples": int(len(z)), "from": 4000,
                         "values": [float(v) for v in z[4000:4032]]}
    out["resample"] = rs
    # beats on generated grooves
    out["grooves"] = {}
    for name, (secs, bpm, bpb) in {"g4-60s": (60, 120, 4), "g4-10s": (10, 120, 4), "g3-45s": (45, 150, 3)}.items():
        g = groove(secs, bpm, bpb)
        res = {"seconds": secs, "bpm": bpm, "beatsPerBar": bpb}
        for variant in ("final0", "small0"):
            f2b = Audio2Beats(checkpoint_path="%s/%s.ckpt" % (a.ckpt_dir, variant), device="cpu", dbn=False)
            beats, down = f2b(g.astype(np.float64), RATE)
            res[variant] = {"beats": [round(float(v), 4) for v in beats], "downbeats": [round(float(v), 4) for v in down]}
        out["grooves"][name] = res
    with open(a.out, "w") as f:
        json.dump(out, f, separators=(",", ":"))
    print("wrote", a.out)


if __name__ == "__main__":
    main()
