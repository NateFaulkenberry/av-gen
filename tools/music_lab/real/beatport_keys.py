#!/usr/bin/env python3
"""A key set nothing was worked out on: the Beatport EDM Key Dataset (Zenodo 1101082, CC BY-SA 4.0 as marked, score only).

  beatport_keys.py LAB [--count 300] [--seed 20261223]

Reads LAB/unpacked/beatport/{audio,keys}, keeps tracks whose label is one plain major or minor key, leaves out any track
that is also in the GiantSteps+ set (gs-<id>), and writes a random sample as LAB/songs/bp-<id> (audio linked, not copied).
"""
import argparse, json, random, re
from pathlib import Path

ap = argparse.ArgumentParser(description="Make the held-back key songs.")
ap.add_argument("lab")
ap.add_argument("--count", type=int, default=300)
ap.add_argument("--seed", type=int, default=20261223)
a = ap.parse_args()
lab = Path(a.lab)
src = lab / "unpacked" / "beatport"
used = {p.name[3:] for p in (lab / "songs").glob("gs-*")}
found = []
for k in sorted((src / "keys").glob("*.txt")):
    m = re.fullmatch(r"([A-G]#?)\s+(major|minor)", k.read_text(errors="replace").strip())
    ident = k.name.split(" ")[0]
    audio = src / "audio" / (k.stem + ".mp3")
    if m and ident.isdigit() and ident not in used and audio.is_file():
        found.append((ident, m[1], m[2], audio))
random.Random(a.seed).shuffle(found)
for ident, tonic, mode, audio in found[:a.count]:
    d = lab / "songs" / f"bp-{ident}"
    d.mkdir(exist_ok=True)
    link = d / "mix.mp3"
    if not link.exists():
        link.symlink_to(audio.resolve())
    truth = {"format": "avgen-music-lab-truth", "version": 1, "id": d.name, "title": d.name, "origin": "Beatport EDM Key Dataset",
             "use": "score", "licence": "CC BY-SA 4.0", "durationSeconds": 120.0, "audio": {"mix": "mix.mp3", "stems": {}},
             "provenance": {"keys": "published"}, "keys": [{"start": 0, "end": None, "tonic": tonic, "mode": mode}]}
    (d / "truth.json").write_text(json.dumps(truth, indent=1) + "\n")
print(f"{len(found)} usable, {min(a.count, len(found))} written")
