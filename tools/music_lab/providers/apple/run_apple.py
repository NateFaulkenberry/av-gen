#!/usr/bin/env python3
"""Runs the Apple MusicUnderstanding helper over the lab's songs, one process at a time.

  swiftc -O -parse-as-library -target arm64-apple-macos27.0 apple_music.swift -o <lab>/bin/apple_music
  run_apple.py --bin <lab>/bin/apple_music --songs <lab>/songs --out <lab>/estimates/apple --include 'aam-*'

Needs macOS 27. A finished song is skipped, so a stopped run carries on. Holdout songs are refused. Nothing is ever
tuned on this output: Apple's licence forbids using it to improve another model.
"""
import argparse, fnmatch, json, subprocess, sys
from pathlib import Path

ap = argparse.ArgumentParser(description="Run the Apple music helper over lab songs.")
ap.add_argument("--bin", required=True)
ap.add_argument("--songs", required=True)
ap.add_argument("--out", required=True)
ap.add_argument("--include", action="append", default=[])
ap.add_argument("--exclude", action="append", default=[])
ap.add_argument("--stems", action="store_true", help="each stem on its own, not the mix")
ap.add_argument("--every", type=int, default=1, help="only every Nth song")
a = ap.parse_args()
out = Path(a.out)
out.mkdir(parents=True, exist_ok=True)
truths = sorted(p for p in Path(a.songs).glob("*/truth.json")
                if any(fnmatch.fnmatch(p.parent.name, g) for g in (a.include or ["*"]))
                and not any(fnmatch.fnmatch(p.parent.name, g) for g in a.exclude))[::a.every]
failed = 0
for p in truths:
    t = json.loads(p.read_text())
    if t.get("use") == "holdout":
        print("skipped (holdout)", t["id"])
        continue
    audio = t["audio"]
    jobs = ([(k, v["file"], "stem:" + k) for k, v in audio["stems"].items()] if a.stems else [("", audio["mix"], "mix")])
    for key, name, kind in jobs:
        dest = out / (t["id"] + ("__" + key if key else "") + ".json")
        if dest.exists():
            continue
        r = subprocess.run([a.bin, str(p.parent / name), t["id"], kind], capture_output=True, text=True)
        if r.returncode:
            failed += 1
            print("FAILED", dest.stem, r.stderr.strip()[:300], flush=True)
        else:
            json.loads(r.stdout)
            dest.write_text(r.stdout)
            print("ok", dest.stem, flush=True)
sys.exit(1 if failed else 0)
