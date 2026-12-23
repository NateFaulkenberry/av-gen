#!/usr/bin/env python3
"""Runs the C++ Beat This! provider (avgen_beat_this_cli) over the lab's songs, one process each.

  run_beat_this_cpp.py --cli <build>/avgen_beat_this_cli --model <models dir> --songs <lab>/songs <lab>/generated/all --out <lab>/estimates/<method>
                       [--method NAME] [--include GLOB]... [--exclude GLOB]...

A finished song is skipped, so a stopped run carries on. Holdout songs are refused. The estimates are scored with
tools/music_lab/score/score.py like any other method.
"""
import argparse, fnmatch, json, subprocess, sys
from pathlib import Path

ap = argparse.ArgumentParser()
ap.add_argument("--cli", required=True)
ap.add_argument("--model", required=True)
ap.add_argument("--songs", nargs="+", required=True)
ap.add_argument("--out", required=True)
ap.add_argument("--method", default="beat_this_cpp")
ap.add_argument("--include", action="append", default=[])
ap.add_argument("--exclude", action="append", default=[])
a = ap.parse_args()
out = Path(a.out)
out.mkdir(parents=True, exist_ok=True)
failed = 0
for p in sorted(q for d in a.songs for q in Path(d).glob("*/truth.json")):
    t = json.loads(p.read_text())
    name = p.parent.name
    if a.include and not any(fnmatch.fnmatch(name, g) for g in a.include):
        continue
    if any(fnmatch.fnmatch(name, g) for g in a.exclude):
        continue
    if t.get("use") == "holdout":
        print("skipped (holdout)", name)
        continue
    dest = out / (t["id"] + ".json")
    if dest.exists():
        continue
    r = subprocess.run([a.cli, "--model", a.model, "--audio", str(p.parent / t["audio"]["mix"]), "--id", t["id"],
                        "--method", a.method, "--cpu"], capture_output=True, text=True)
    if r.returncode:
        failed += 1
        print("FAILED", name, r.stderr.strip()[-300:], flush=True)
        continue
    line = r.stdout.strip().splitlines()[-1]       # the audio loader logs a line first; the estimate is the last
    json.loads(line)
    dest.write_text(line + "\n")
    print("ok", name, flush=True)
sys.exit(1 if failed else 0)
