#!/usr/bin/env python3
"""E4: Basic Pitch (github.com/spotify/basic-pitch, Apache-2.0), its ONNX model through onnxruntime, over the
melodic stems of the msx-* songs (the stems that have a MIDI file in the dataset). One process per stem.

  <lab>/venv-models/bin/python run_basic_pitch.py --songs <lab>/songs --model <lab>/downloads/basic_pitch/src/basic_pitch/saved_models/icassp_2022/nmp.onnx \
      --out <lab>/estimates [--method basic_pitch] [--midi-dir <lab>/unpacked/mshoxxdb]

Default settings of the project, nothing tuned. Writes `estimates/<method>/<song>__<stem>.json` in the shared format,
with `input` "stem:<key>", `onsets` {<stem>: [...]} and `noteEvents` [[start, end, midiPitch, amplitude], ...].
TensorFlow is not installed and not needed.
"""
import argparse
import json
import logging
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import common  # noqa: E402


def midi_file(midi_dir, truth, stem):
    """The dataset's MIDI for one stem, or None. Folder = title with underscores + _v1."""
    f = truth["title"].replace(" ", "_") + "_v1"
    p = os.path.join(midi_dir, f, "%s_%s.mid" % (f, stem))
    return p if os.path.isfile(p) else None


def one(a):
    logging.disable(logging.WARNING)
    from basic_pitch.inference import predict
    sid, stem, path = a.one
    with common.Timer() as t:
        _, _, events = predict(path, a.model)
    notes = sorted([round(float(s), 4), round(float(e), 4), int(p), round(float(amp), 3)] for s, e, p, amp, _ in events)
    est = {"format": "avgen-music-lab-estimate", "version": 1, "id": "%s__%s" % (sid, stem), "song": sid,
           "method": a.method, "methodVersion": "basic-pitch 0.4.0 nmp.onnx, onnxruntime, default thresholds",
           "input": "stem:" + stem, "onsets": {stem: sorted({n[0] for n in notes})}, "noteEvents": notes,
           "cost": {"seconds": round(t.seconds, 3), "peakMemoryMb": round(common.peak_mb(), 1), "cached": False}}
    print(json.dumps(est))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--songs", nargs="+")
    ap.add_argument("--model", required=True)
    ap.add_argument("--midi-dir")
    ap.add_argument("--method", default="basic_pitch")
    ap.add_argument("--out")
    ap.add_argument("--include", action="append", default=["msx-*"])
    ap.add_argument("--force", action="store_true")
    ap.add_argument("--one", nargs=3, metavar=("SONG", "STEM", "AUDIO"))
    a = ap.parse_args()
    if a.one:
        return one(a)
    items = []
    for sid, d, t in common.select_songs(a.songs, a.include):
        for stem in t["audio"]["stems"]:
            if midi_file(a.midi_dir, t, stem):
                items.append((sid, stem, common.audio_path(d, t, stem)))
    return 1 if common.drive(os.path.abspath(__file__), a, items, os.path.join(a.out, a.method),
                             lambda it: "%s__%s" % (it[0], it[1]), ["--model", a.model, "--method", a.method]) else 0


if __name__ == "__main__":
    sys.exit(main())
