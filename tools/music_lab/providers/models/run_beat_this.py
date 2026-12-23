#!/usr/bin/env python3
"""E3: Beat This! (github.com/CPJKU/beat_this, MIT) over the lab's songs, one process per song.

  <lab>/venv-models/bin/python run_beat_this.py --songs <lab>/songs <lab>/generated/all \
      --ckpt <lab>/downloads/beat_this/ckpt/final0.ckpt --method beat_this --out <lab>/estimates [--device mps|cpu]

The checkpoint is a local file, loaded by the project's code with torch.load(weights_only=True); nothing is fetched
at run time. No madmom: peaks are the project's "minimal" post-processing (the DBN one needs madmom, whose licence
is not ours to rely on). Beats per bar is the median number of beats between consecutive bar lines; tempo is
the median beat spacing (the model gives none).
"""
import argparse
import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import common  # noqa: E402


def one(a):
    import torch
    from beat_this.inference import File2Beats
    sid, path, dur = a.one[0], a.one[1], float(a.one[2])
    with common.Timer() as t_load:
        dev = a.device
        f2b = File2Beats(checkpoint_path=a.ckpt, device=dev, dbn=False)
    with common.Timer() as t:
        beats, down = f2b(path)
        if dev == "mps":
            torch.mps.synchronize()
    beats = [round(float(x), 4) for x in beats]
    down = [round(float(x), 4) for x in down]
    bpb = None
    if len(down) >= 2:
        counts = sorted(sum(1 for b in beats if d0 - 1e-3 <= b < d1 - 1e-3) for d0, d1 in zip(down, down[1:]))
        bpb = int(counts[len(counts) // 2])
    est = {"format": "avgen-music-lab-estimate", "version": 1, "id": sid, "method": a.method,
           "methodVersion": "beat_this 1.1.0 %s, minimal post-processing, %s" % (os.path.basename(a.ckpt), dev),
           "input": "mix", "beats": beats, "downbeats": down,
           "tempo": common.tempo_from_beats(beats, dur),
           "meter": [{"start": 0, "beatsPerBar": bpb, "beatUnit": 4}] if bpb else [],
           "cost": {"seconds": round(t.seconds, 3), "peakMemoryMb": round(common.peak_mb(), 1), "cached": False,
                    "modelLoadSeconds": round(t_load.seconds, 3), "device": dev},
           "notes": ["no beat confidence from this model", "tempo is the median beat spacing"]}
    print(json.dumps(est))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--songs", nargs="+")
    ap.add_argument("--ckpt", required=True)
    ap.add_argument("--method", default="beat_this")
    ap.add_argument("--out")
    ap.add_argument("--device", default="mps")
    ap.add_argument("--include", action="append")
    ap.add_argument("--exclude", action="append", default=[])
    ap.add_argument("--force", action="store_true")
    ap.add_argument("--one", nargs=3, metavar=("ID", "AUDIO", "SECONDS"))
    a = ap.parse_args()
    if a.one:
        return one(a)
    items = [(i, common.audio_path(d, t), t.get("durationSeconds", 0)) for i, d, t in
             common.select_songs(a.songs, a.include, a.exclude)]
    extra = ["--ckpt", a.ckpt, "--method", a.method, "--device", a.device]
    return 1 if common.drive(os.path.abspath(__file__), a, items, os.path.join(a.out, a.method), lambda it: it[0],
                             extra) else 0


if __name__ == "__main__":
    sys.exit(main())
