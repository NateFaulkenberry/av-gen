#!/usr/bin/env python3
"""Check every converted song in <lab>/songs against FORMAT.md and the audio files.

    python3 -I verify.py <lab-folder> [--id ID ...] [--no-audio]

Exit code 1 if any song has an error. A different rate between a stem and the mix is an error. A different length is
printed as a note (the truth notes say why), never an error.

Uses soundfile (the lab venv). Run with `python -I`."""
import argparse
import json
import os
import sys

TONICS = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"}
ROLES = {"drums", "bass", "synth", "vocal", "other"}
EVENT_TYPES = {"build", "drop", "break", "entrance", "exit", "silence"}
REL_TYPES = {"together", "alternating", "same grid", "unrelated"}
PROVENANCE = {"generated", "published", "rule", "read", "heard"}
USES = {"tune", "score", "holdout"}


def is_non_commercial(licence):
    s = (licence or "").upper()
    return "-NC" in s or " NC" in s or "NONCOMMERCIAL" in s.replace("-", "").replace(" ", "")


def _spans(items, name, errors, need=()):
    for i, it in enumerate(items):
        if not isinstance(it, dict) or not (it.get("start", 0) >= 0) or "end" in it and it["end"] <= it["start"]:
            errors.append("%s[%d]: bad span" % (name, i))
            continue
        for k in need:
            if k not in it:
                errors.append("%s[%d]: missing %s" % (name, i, k))


def check_truth(t):
    e = []
    if t.get("format") != "avgen-music-lab-truth" or t.get("version") != 1:
        e.append("format/version wrong")
    for k in ("id", "title", "origin", "use", "licence", "durationSeconds", "audio"):
        if k not in t:
            e.append("missing %s" % k)
    if t.get("origin") not in ("generated", "real"):
        e.append("origin")
    if t.get("use") not in USES:
        e.append("use")
    if is_non_commercial(t.get("licence")) and t.get("use") != "score":
        e.append("non-commercial material must have use: score")
    au = t.get("audio") or {}
    if "mix" not in au or not isinstance(au.get("stems", {}), dict):
        e.append("audio needs mix and a stems map")
    for k, s in (au.get("stems") or {}).items():
        if s.get("role") not in ROLES:
            e.append("stem %s: role %r not allowed" % (k, s.get("role")))
        if "file" not in s:
            e.append("stem %s: no file" % k)
    for i, it in enumerate(t.get("tempo", [])):
        if not (it.get("bpm", 0) > 0) or it.get("end", 1) <= it.get("start", 0):
            e.append("tempo[%d]: bad span or bpm" % i)
    _spans(t.get("meter", []), "meter", e, ("beatsPerBar", "beatUnit"))
    for i, it in enumerate(t.get("keys", [])):
        if it.get("tonic") not in TONICS or it.get("mode") not in ("major", "minor"):
            e.append("keys[%d]: tonic or mode not allowed" % i)
        if it.get("end", 1) <= it.get("start", 0):
            e.append("keys[%d]: bad span" % i)
    _spans(t.get("sections", []), "sections", e, ("label", "group", "occurrence"))
    for i, it in enumerate(t.get("sections", [])):
        if it.get("label") != str(it.get("label", "")).lower():
            e.append("sections[%d]: label not lower case" % i)
    _spans(t.get("chords", []), "chords", e, ("label",))
    _spans(t.get("events", []), "events", e, ("type",))
    for i, it in enumerate(t.get("events", [])):
        if it.get("type") not in EVENT_TYPES:
            e.append("events[%d]: type" % i)
    for i, it in enumerate(t.get("relations", [])):
        if it.get("type") not in REL_TYPES:
            e.append("relations[%d]: type" % i)
    for name in ("beats", "downbeats"):
        v = t.get(name)
        if v is not None and (any(b < 0 for b in v) or any(v[i + 1] <= v[i] for i in range(len(v) - 1))):
            e.append("%s: must be increasing and not negative" % name)
    for k, spans in (t.get("activity") or {}).items():
        for s in spans:
            if not (0 <= s[0] < s[1]):
                e.append("activity %s: bad span" % k)
                break
        if k not in au.get("stems", {}):
            e.append("activity key %s is not a listed stem" % k)
    for k, v in (t.get("provenance") or {}).items():
        if v not in PROVENANCE:
            e.append("provenance %s: %r" % (k, v))
    return e


def check_song(songdir, audio=True):
    """Returns (errors, report lines)."""
    t = json.load(open(os.path.join(songdir, "truth.json")))
    errors = check_truth(t)
    rep = []
    if not audio:
        return errors, rep
    import soundfile as sf
    au = t.get("audio", {})
    ref = None
    items = [("mix", au.get("mix"))] + [(k, s.get("file")) for k, s in (au.get("stems") or {}).items()]
    for key, rel in items:
        if not rel:
            continue
        p = os.path.join(songdir, rel)
        if not os.path.exists(p):
            errors.append("%s: file missing (%s)" % (key, rel))
            continue
        try:
            i = sf.info(p)
        except Exception as ex:
            errors.append("%s: does not load: %s" % (key, ex))
            continue
        cur = (i.samplerate, i.frames / i.samplerate)
        if ref is None:
            ref = cur
            if t.get("durationSeconds") and abs(cur[1] - t["durationSeconds"]) > 0.01:
                errors.append("durationSeconds %.3f differs from mix %.3f" % (t["durationSeconds"], cur[1]))
        else:
            if cur[0] != ref[0]:
                errors.append("%s: rate %d differs from mix %d" % (key, cur[0], ref[0]))
            d = cur[1] - ref[1]
            if abs(d) > 0.001:
                rep.append("%s: length differs from mix by %+.3f s" % (key, d))
    return errors, rep


def main(argv=None):
    ap = argparse.ArgumentParser()
    ap.add_argument("lab")
    ap.add_argument("--id", action="append")
    ap.add_argument("--no-audio", action="store_true")
    a = ap.parse_args(argv)
    root = os.path.join(a.lab, "songs")
    bad = n = 0
    for sid in sorted(os.listdir(root)):
        if a.id and sid not in a.id:
            continue
        if not os.path.exists(os.path.join(root, sid, "truth.json")):
            continue
        n += 1
        errs, rep = check_song(os.path.join(root, sid), audio=not a.no_audio)
        for r in rep:
            print("note  %s: %s" % (sid, r))
        for x in errs:
            print("ERROR %s: %s" % (sid, x))
        bad += 1 if errs else 0
    print("%d songs checked, %d with errors" % (n, bad))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
