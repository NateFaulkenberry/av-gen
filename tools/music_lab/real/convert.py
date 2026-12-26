#!/usr/bin/env python3
"""Turn the downloaded sets into <lab>/songs/<id>/ with truth.json (see ../FORMAT.md).

    python3 -I convert.py <lab-folder> <set> [--force]
    sets: eif, jazz, msx, cand, aam, gs, spheres, ccm, lrf, all

Everything it reads is untrusted data: archives are listed and checked before unpacking and nothing in them is run.
Converted truth from a dataset stays in the lab folder and is never committed. Needs the lab venv (soundfile, numpy,
mido, openpyxl); run it with `python -I`."""
import csv
import json
import os
import re
import shutil
import sys

import numpy as np
import soundfile as sf

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)  # python -I does not add the script's folder
import labio  # noqa: E402
ROLES = ("drums", "bass", "synth", "vocal", "other")
MAX_GROUPS = 8


def load_groups():
    return json.load(open(os.path.join(HERE, "groups.json")))["songs"]


def stem_key(filename, prefix):
    """'3.Sodium_Stem_K & SN.wav' -> 'k_sn'."""
    n = os.path.splitext(os.path.basename(filename))[0]
    n = n[len(prefix + "_Stem_"):] if n.startswith(prefix + "_Stem_") else n
    return re.sub(r"[^a-z0-9]+", "_", n.lower()).strip("_")


def check_groups(stem_keys, groups):
    if len(groups) > MAX_GROUPS:
        raise ValueError("more than %d groups" % MAX_GROUPS)
    seen = {}
    for g, spec in groups.items():
        if spec["role"] not in ROLES:
            raise ValueError("group %s: role %r not allowed" % (g, spec["role"]))
        for m in spec["members"]:
            if m in seen:
                raise ValueError("stem %s is in groups %s and %s" % (m, seen[m], g))
            seen[m] = g
    missing = set(stem_keys) - set(seen)
    extra = set(seen) - set(stem_keys)
    if missing or extra:
        raise ValueError("groups do not match the stems: missing %s, unknown %s" % (sorted(missing), sorted(extra)))
    return seen


def shift_spans(spans, offset, duration):
    """Move spans by offset seconds, clip to [0, duration], drop spans that vanish."""
    out = []
    for a, b in spans:
        a, b = max(0.0, a + offset), min(duration, b + offset)
        if b - a > 1e-6:
            out.append([round(a, 4), round(b, 4)])
    return out


def write_json(path, obj):
    with open(path, "w") as f:
        json.dump(obj, f, indent=1)
        f.write("\n")


def base_truth(sid, title, licence, use, duration, mix, stems, origin="real"):
    return {"format": "avgen-music-lab-truth", "version": 1, "id": sid, "title": title, "origin": origin, "use": use,
            "licence": licence, "durationSeconds": round(duration, 4),
            "audio": {"mix": mix, "stems": stems}, "provenance": {}, "notes": []}


# ---- core songs built from loose stems ----------------------------------------------------------------------------
def build_core(lab, sid, title, licence, use, raw, mix_path=None, groups=None, roles=None, extra=None, notes=None,
               force=False):
    """songs/<id>/ with stems/, optional groups/, mix.<ext> and truth.json (tempo/key etc. come in `extra`).
    Without a mix: mix = plain sum of the stems at a peak of -1 dBFS and the same scale applied to the stems."""
    songdir = os.path.join(lab, "songs", sid)
    if force:
        shutil.rmtree(songdir, ignore_errors=True)
    os.makedirs(os.path.join(songdir, "stems"), exist_ok=True)
    notes = list(notes or [])
    scale = None
    if mix_path:
        ext = os.path.splitext(mix_path)[1]
        shutil.copy2(mix_path, os.path.join(songdir, "mix" + ext))
        stem_files = {}
        for k, p in raw.items():
            dst = os.path.join(songdir, "stems", k + os.path.splitext(p)[1])
            shutil.copy2(p, dst)
            stem_files[k] = dst
        mix_name = "mix" + ext
    else:
        keys = list(raw)
        scale = labio.write_sum_mix([raw[k] for k in keys], os.path.join(songdir, "mix.wav"),
                                    scaled_stem_dir=os.path.join(songdir, "stems"),
                                    out_names=[k + ".wav" for k in keys])
        stem_files = {k: os.path.join(songdir, "stems", k + ".wav") for k in keys}
        mix_name = "mix.wav"
        notes.append("There is no mix file in the download: mix.wav is the plain sum of the stems scaled to a peak of "
                     "-1 dBFS (scale %.5f), and the same scale is applied to the stems written here." % scale)
    mi = labio.info(os.path.join(songdir, mix_name))
    rel = lambda p: os.path.relpath(p, songdir)
    if groups:
        seen = check_groups(list(raw), groups)
        os.makedirs(os.path.join(songdir, "groups"), exist_ok=True)
        used = {}
        for g, sp in groups.items():
            out = os.path.join(songdir, "groups", g + ".wav")
            labio.sum_to_file([stem_files[k] for k in sp["members"]], out)
            used[g] = {"file": rel(out), "role": sp["role"], "label": sp["label"], "members": sp["members"]}
        all_stems = {k: {"file": rel(p), "role": groups[seen[k]]["role"], "label": k.replace("_", " "), "group": seen[k]}
                     for k, p in stem_files.items()}
        notes.append("audio.stems is the grouping (see groups.json); audio.allStems are the originals.")
    else:
        used = {k: {"file": rel(p), "role": (roles or {}).get(k, "other"), "label": k.replace("_", " ")}
                for k, p in stem_files.items()}
        all_stems = None
    t = base_truth(sid, title, licence, use, mi["seconds"], mix_name, used)
    if all_stems:
        t["audio"]["allStems"] = all_stems
    t["activity"] = {k: labio.activity_for_file(os.path.join(songdir, v["file"])) for k, v in used.items()}
    if all_stems:
        t["activityAllStems"] = {k: labio.activity_for_file(os.path.join(songdir, v["file"]))
                                 for k, v in all_stems.items()}
    t["provenance"]["activity"] = "rule"
    notes.append("Activity rule: 20 ms RMS above -60 dBFS and within 45 dB of the stem's loudest window; gaps under 1 s "
                 "joined; bursts under 0.25 s dropped.")
    for k, v in (extra or {}).items():
        if k == "provenance":
            t["provenance"].update(v)
        else:
            t[k] = v(mi["seconds"]) if callable(v) else v
    t["notes"] += notes
    write_json(os.path.join(songdir, "truth.json"), t)
    return {"id": sid, "seconds": mi["seconds"], "rate": mi["rate"], "stems": len(raw), "groups": len(groups or {}),
            "scale": scale}


# ---- Everything is Free ------------------------------------------------------------------------------------
EIF_SONGS = [
    {"id": "r1-sodium", "title": "Sodium", "prefix": "3.Sodium", "zip": "3.Sodium_STEMS.zip", "folder": "eif-sodium",
     "bpm": 140.0, "tonic": "G", "mode": "minor", "use": "tune", "groups": "r1"},
    {"id": "r2-potassium", "title": "Potassium", "prefix": "4.Potassium", "zip": "4.Potassium_STEMS.zip",
     "folder": "eif-potassium", "bpm": 90.0, "tonic": "C", "mode": "major", "use": "tune", "groups": "r2"},
    {"id": "r3-lithium", "title": "Lithium", "prefix": "2.Lithium", "zip": "2.Lithium_STEMS.zip",
     "folder": "eif-lithium", "bpm": 124.0, "tonic": "G", "mode": "minor", "use": "holdout", "groups": "r3"},
]


def convert_eif(lab, spec, groups_all, force=False):
    sid = spec["id"]
    songdir = os.path.join(lab, "songs", sid)
    if os.path.exists(os.path.join(songdir, "truth.json")) and not force:
        return None
    src = os.path.join(lab, "unpacked", spec["folder"])
    if force:                                      # start again from the archive
        shutil.rmtree(src, ignore_errors=True)
        shutil.rmtree(songdir, ignore_errors=True)
    inner = os.path.join(src, spec["prefix"] + "_STEMS")
    if not os.path.isdir(inner):
        labio.safe_unzip(os.path.join(lab, "downloads", spec["folder"], spec["zip"]), src)
    master = os.path.join(inner, spec["prefix"] + "_Master.wav")
    raw = {}
    for fn in sorted(os.listdir(inner)):
        if fn.endswith(".wav") and "_Stem_" in fn:
            raw[stem_key(fn, spec["prefix"])] = os.path.join(inner, fn)
    groups = groups_all[spec["groups"]]
    seen = check_groups(list(raw), groups)
    os.makedirs(os.path.join(songdir, "stems"), exist_ok=True)
    os.makedirs(os.path.join(songdir, "groups"), exist_ok=True)
    shutil.move(master, os.path.join(songdir, "mix.wav"))
    for k, p in raw.items():
        shutil.move(p, os.path.join(songdir, "stems", k + ".wav"))
    mix = os.path.join(songdir, "mix.wav")
    stem_paths = {k: os.path.join(songdir, "stems", k + ".wav") for k in raw}
    mi = labio.info(mix)
    # where the stems sit in the supplied master (agreed stem by stem), and the plain sum's gain there
    s, rate = labio.stem_sum_mono(list(stem_paths.values()))
    m, _ = labio.mono_of(mix)
    found = labio.stem_lag(m, ((k, labio.mono_of(p)[0]) for k, p in stem_paths.items()), rate)
    if found is None:
        raise ValueError("%s: the stems do not agree on where they sit in the master" % sid)
    lag = found["lag"]
    lag_s = offset = lag / rate
    corr = labio.aligned_correlation(m, s, lag)
    aa, bb = (m[lag:], s) if lag >= 0 else (m, s[-lag:])
    n = min(len(aa), len(bb))
    gain = float((aa[:n] * bb[:n]).sum() / max(float((bb[:n] ** 2).sum()), 1e-30))
    # groups
    gstems = {}
    for g, spec_g in groups.items():
        out = os.path.join(songdir, "groups", g + ".wav")
        labio.sum_to_file([stem_paths[k] for k in spec_g["members"]], out)
        gstems[g] = {"file": "groups/%s.wav" % g, "role": spec_g["role"], "label": spec_g["label"],
                     "members": spec_g["members"]}
    all_stems = {k: {"file": "stems/%s.wav" % k, "role": groups[seen[k]]["role"], "label": k.replace("_", " "),
                     "group": seen[k]} for k in raw}
    t = base_truth(sid, spec["title"], "CC0 1.0", spec["use"], mi["seconds"], "mix.wav", gstems)
    t["audio"]["allStems"] = all_stems
    t["tempo"] = [{"start": 0, "end": round(mi["seconds"], 4), "bpm": spec["bpm"], "bpmEnd": spec["bpm"]}]
    t["keys"] = [{"start": 0, "end": round(mi["seconds"], 4), "tonic": spec["tonic"], "mode": spec["mode"]}]
    t["activity"] = {g: shift_spans(labio.activity_for_file(os.path.join(songdir, "groups", g + ".wav")), offset,
                                    mi["seconds"]) for g in groups}
    t["activityAllStems"] = {k: shift_spans(labio.activity_for_file(p), offset, mi["seconds"])
                             for k, p in stem_paths.items()}
    t["masterAlignment"] = {"lagSamples": lag, "lagSeconds": round(lag_s, 6), "gain": round(gain, 4),
                            "correlation": round(corr, 4), "shiftApplied": offset != 0.0,
                            "agreeingBlocks": found["votes"], "ofBlocks": found["of"], "agreeingStems": found["stems"],
                            "spreadMs": found["spreadMs"],
                            "stemSumSeconds": round(len(s) / rate, 4), "masterSeconds": round(mi["seconds"], 4)}
    t["provenance"].update({"tempo": "published", "keys": "published", "activity": "rule"})
    t["notes"] += ["mix.wav is the artist's master, kept as supplied; it is not the stem sum (gain %.3f, lag %.1f ms, "
                   "correlation %.2f)." % (gain, lag_s * 1000, corr),
                   "Activity times are shifted by the measured lag into mix time. Rule: 20 ms RMS above -60 dBFS and "
                   "within 45 dB of the stem's loudest window; gaps under 1 s joined; bursts under 0.25 s dropped.",
                   "The stems are %.3f s longer than the master (stem sum %.3f s, master %.3f s)."
                   % (len(s) / rate - mi["seconds"], len(s) / rate, mi["seconds"]),
                   "audio.stems is the grouping (see groups.json); audio.allStems are the originals.",
                   "Sections and events are not marked yet."]
    write_json(os.path.join(songdir, "truth.json"), t)
    return {"id": sid, "lagSamples": lag, "lagSeconds": lag_s, "gain": gain, "seconds": mi["seconds"], "rate": mi["rate"],
            "stems": len(raw), "groups": len(groups), "stemSumSeconds": len(s) / rate}


def run_eif(lab, force=False):
    g = load_groups()
    return [convert_eif(lab, spec, g, force) for spec in EIF_SONGS]


# ---- shared: links to audio kept where it was unpacked ---------------------------------------------------------
def link_audio(src, dst):
    """Bulk songs point at the unpacked file instead of copying it (symlink inside the lab folder)."""
    if os.path.lexists(dst):
        os.remove(dst)
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    os.symlink(os.path.abspath(src), dst)


def ensure_unpacked(lab, name, zip_rel):
    """Unpack downloads/<zip_rel> into unpacked/<name> once (listed and checked first by safe_unzip)."""
    dest = os.path.join(lab, "unpacked", name)
    if not (os.path.isdir(dest) and os.listdir(dest)):
        labio.safe_unzip(os.path.join(lab, "downloads", zip_rel), dest)
    return dest


def write_song(lab, truth):
    d = os.path.join(lab, "songs", truth["id"])
    os.makedirs(d, exist_ok=True)
    write_json(os.path.join(d, "truth.json"), truth)


# ---- Candombe -----------------------------------------------------------------------------------------------
def parse_candombe(text):
    """Rows 'time,bar.beat'. Returns beats, downbeats, beats per bar (the highest beat number seen)."""
    beats, downs, per = [], [], 0
    for line in text.splitlines():
        parts = line.strip().split(",")
        if len(parts) != 2:
            continue
        try:
            t = float(parts[0])
            bar, beat = parts[1].strip().split(".")
            beat = int(beat)
            int(bar)
        except ValueError:
            continue
        beats.append(t)
        if beat == 1:
            downs.append(t)
        per = max(per, beat)
    return beats, downs, per


def run_cand(lab, force=False):
    ann = os.path.join(ensure_unpacked(lab, "cand-annot", "candombe/candombe_annotations.zip"),
                       "candombe_annotations", "with_bar_number")
    aud = os.path.join(ensure_unpacked(lab, "cand-audio", "candombe/candombe_audio.zip"), "candombe_audio")
    n = 0
    for fn in sorted(os.listdir(ann)):
        if not fn.endswith(".csv"):
            continue
        name = fn[:-4]
        flac = os.path.join(aud, name + ".flac")
        if not os.path.exists(flac):
            continue
        beats, downs, per = parse_candombe(open(os.path.join(ann, fn), encoding="utf-8", errors="replace").read())
        songdir = os.path.join(lab, "songs", "cand-" + name)
        link_audio(flac, os.path.join(songdir, "mix.flac"))
        dur = labio.info(flac)["seconds"]
        t = base_truth("cand-" + name, "Candombe " + name, "CC BY 4.0", "tune", dur, "mix.flac", {})
        t["meter"] = [{"start": 0, "beatsPerBar": per, "beatUnit": 4}]
        t["beats"], t["downbeats"] = beats, downs
        t["provenance"].update({"beats": "published", "downbeats": "published", "meter": "published"})
        t["notes"] += ["Beats and downbeats annotated by an expert. No tempo is published, so none is given.",
                       "Meter is the highest beat number in the labels."]
        write_song(lab, t)
        n += 1
    return {"converted": n, "fields": ["beats", "downbeats", "meter"]}


# ---- Tiny AAM -----------------------------------------------------------------------------------------------
def parse_arff(text):
    attrs, rows, data = [], [], False
    for line in text.splitlines():
        s = line.strip()
        if not s:
            continue
        if s.startswith("%"):
            continue
        if data or (attrs and not s.startswith("@")):    # some files leave out the @DATA line
            data = True
            rows.append(next(csv.reader([s], quotechar="'")))
        elif s.upper().startswith("@ATTRIBUTE"):
            m = re.match(r"@ATTRIBUTE\s+'(.*)'\s+\w+", s, re.I)
            attrs.append(m.group(1) if m else s)
        elif s.upper().startswith("@DATA"):
            data = True
    return attrs, rows


def chord_label(name):
    m = re.match(r"^([A-G][#b]?)(.*)$", name)
    return "%s:%s" % (m.group(1), m.group(2)) if m and m.group(2) else name


def key_from_short(name):
    m = re.match(r"^([A-G][#b]?)(maj|min)$", name)
    if not m:
        return None
    return key_of("%s %s" % (m.group(1), "major" if m.group(2) == "maj" else "minor"))


def aam_truth_fields(beat_text, seg_text, duration):
    _, rows = parse_arff(beat_text)
    times = [float(r[0]) for r in rows]
    t = {"beats": times, "downbeats": [float(r[0]) for r in rows if int(float(r[2])) == 1],
         "meter": [{"start": 0, "beatsPerBar": max(int(float(r[2])) for r in rows), "beatUnit": 4}]}
    chords = []
    for r in rows:
        lab = chord_label(r[3])
        if chords and chords[-1]["label"] == lab:
            continue
        if chords:
            chords[-1]["end"] = float(r[0])
        chords.append({"start": float(r[0]), "end": duration, "label": lab})
    t["chords"] = chords
    _, seg = parse_arff(seg_text)
    ends_at = [float(r[0]) for r in seg if r[1] == "end"]
    if ends_at:                                    # the annotated length; an MP3 can carry a little padding after it
        duration = min(duration, ends_at[0]) if ends_at[0] > 0 else duration
        for c in chords:
            c["end"] = duration if c["end"] > duration else c["end"]
    body = [r for r in seg if r[1] != "end"]
    starts = [float(r[0]) for r in body]
    ends = starts[1:] + [duration]
    occ, sections, keys, tempo = {}, [], [], []
    for r, a, b in zip(body, starts, ends):
        g = r[1]
        sections.append({"start": a, "end": b, "label": g.lower(), "group": g, "occurrence": occ.get(g, 0)})
        occ[g] = occ.get(g, 0) + 1
        k = key_from_short(r[3])
        if k and keys and (keys[-1]["tonic"], keys[-1]["mode"]) == k:
            keys[-1]["end"] = b
        elif k:
            keys.append({"start": a, "end": b, "tonic": k[0], "mode": k[1]})
        bpm = float(r[2])
        if tempo and tempo[-1]["bpm"] == bpm:
            tempo[-1]["end"] = b
        else:
            tempo.append({"start": a, "end": b, "bpm": bpm, "bpmEnd": bpm})
    t["sections"], t["keys"], t["tempo"] = sections, keys, tempo
    return t


def aam_onsets(text):
    attrs, rows = parse_arff(text)
    out = {}
    for j, a in enumerate(attrs[1:], 1):
        name = a.replace("Onset events of ", "")
        ts = []
        for r in rows:
            cell = r[j].strip("[]")
            if cell and any(not tok.strip().startswith("+") for tok in cell.split(",")):
                ts.append(float(r[0]))
        out[name] = ts
    return out


def aam_role(name):
    if name == "Drums":
        return "drums"
    return "bass" if "Bass" in name else "other"


def run_aam(lab, force=False):
    root = ensure_unpacked(lab, "aam", "tinyaam/tinyAAM.zip")
    n = 0
    for fn in sorted(os.listdir(os.path.join(root, "audio-mixes-mp3"))):
        num = fn.split("_")[0]
        mix = os.path.join(root, "audio-mixes-mp3", fn)
        ann = os.path.join(root, "annotations")
        if not os.path.exists(os.path.join(ann, num + "_beatinfo.arff")):
            continue
        dur = labio.info(mix)["seconds"]
        sid = "aam-" + num
        songdir = os.path.join(lab, "songs", sid)
        link_audio(mix, os.path.join(songdir, "mix.mp3"))
        stems = {}
        for sfn in sorted(os.listdir(os.path.join(root, "audio-multitracks-mp3"))):
            if sfn.startswith(num + "_") and sfn.endswith(".mp3"):
                inst = sfn[len(num) + 1:-4]
                link_audio(os.path.join(root, "audio-multitracks-mp3", sfn), os.path.join(songdir, "stems", inst + ".mp3"))
                stems[inst] = {"file": "stems/%s.mp3" % inst, "role": aam_role(inst), "label": inst}
        rd = lambda suffix: open(os.path.join(ann, "%s_%s.arff" % (num, suffix)), encoding="utf-8", errors="replace").read()
        t = base_truth(sid, "Tiny AAM " + num, "CC BY 4.0", "tune", dur, "mix.mp3", stems)
        f = aam_truth_fields(rd("beatinfo"), rd("segments"), dur)
        t.update(f)
        t["onsets"] = {k: v for k, v in aam_onsets(rd("onsets")).items() if k in stems}
        t["provenance"].update({k: "published" for k in ("beats", "downbeats", "meter", "chords", "sections", "keys",
                                                         "tempo", "onsets")})
        t["notes"] += ["Computer-composed songs; annotations are the generator's own, published with the set.",
                       "Audio is MP3, linked from the unpacked folder."]
        write_song(lab, t)
        n += 1
    return {"converted": n, "fields": ["beats", "downbeats", "meter", "chords", "sections", "keys", "tempo", "onsets"]}


# ---- GiantSteps+ (key only) ---------------------------------------------------------------------------------------
def key_of(name):
    """'G minor', 'Ab minor phrygian', 'A minor | C major' -> (tonic with sharps, 'major'|'minor') or None."""
    first = (name or "").split("|")[0].strip().replace("^", "").replace("_", "b")   # the sheet writes E-flat as "E_"
    m = re.match(r"^([A-Ga-g])([#b]?)\s*(.*)$", first)
    if not m:
        return None
    flats = {"Db": "C#", "Eb": "D#", "Gb": "F#", "Ab": "G#", "Bb": "A#", "Cb": "B", "Fb": "E"}
    tonic = m.group(1).upper() + m.group(2)
    tonic = flats.get(tonic, tonic)
    rest = m.group(3).lower().split()
    if not rest:
        return None
    if rest[0] in ("m", "min", "minor"):
        mode = "minor"
    elif rest[0] in ("maj", "major"):
        mode = "major"
    elif rest[0] in ("dorian", "phrygian", "aeolian", "aeonian", "locrian"):
        mode = "minor"
    elif rest[0] in ("mixolydian", "lydian", "ionian"):
        mode = "major"
    else:
        return None
    return tonic, mode


def _gs_seconds(v):
    import datetime
    if isinstance(v, datetime.time):
        return float(v.hour * 60 + v.minute), None
    if isinstance(v, str):
        def mmss(x):
            a, b = x.strip().split(":")
            return int(a) * 60 + int(b)
        try:
            if "-" in v:
                a, b = v.split("-")
                return float(mmss(a)), float(mmss(b))
            return float(mmss(v)), None
        except ValueError:
            return None
    return None


def gs_keys(global_name, change, duration):
    g = key_of(global_name)
    if g is None:
        return None
    duration = round(duration, 4)
    mk = lambda a, b, k: {"start": a, "end": b, "tonic": k[0], "mode": k[1]}
    if change:
        c, when = key_of(change[0]), _gs_seconds(change[1])
        if c and when and 0 < when[0] < duration and (when[1] is None or when[0] < when[1] <= duration):
            if when[1] is None:
                return [mk(0, when[0], g), mk(when[0], duration, c)]
            out = [mk(0, when[0], g), mk(when[0], when[1], c)]
            if when[1] < duration:
                out.append(mk(when[1], duration, g))
            return out
    return [mk(0, duration, g)]


def run_gs(lab, force=False):
    import openpyxl
    wb = openpyxl.load_workbook(os.path.join(lab, "downloads", "giantsteps", "GiantSteps+.xlsx"), read_only=True)
    ws = wb.worksheets[0]
    audio_root = ensure_unpacked(lab, "gs-audio", "giantsteps/audio.zip")
    files = {}
    for dp, _, fns in os.walk(audio_root):
        for fn in fns:
            if fn.endswith(".mp3") or fn.endswith(".wav"):
                files[fn.split(" ")[0].split(".")[0]] = os.path.join(dp, fn)
    n = skipped = 0
    for i, r in enumerate(ws.iter_rows(values_only=True)):
        if i == 0 or r[0] is None:
            continue
        tid = str(r[0])
        src = files.get(tid)
        if not src:
            skipped += 1
            continue
        dur = labio.info(src)["seconds"]
        change = (r[13], r[12]) if r[13] and r[12] else None
        keys = gs_keys(r[7], change, dur)
        if keys is None:
            skipped += 1
            continue
        ext = os.path.splitext(src)[1]
        songdir = os.path.join(lab, "songs", "gs-" + tid)
        link_audio(src, os.path.join(songdir, "mix" + ext))
        t = base_truth("gs-" + tid, "GiantSteps+ %s" % tid, "CC BY-SA 4.0", "score", dur, "mix" + ext, {})
        t["keys"] = keys
        t["provenance"]["keys"] = "published"
        t["notes"] += ["Key only. Annotation confidence %s. Audio is a store preview, linked from the unpacked folder."
                       % r[8]]
        if r[7] and "|" in str(r[7]):
            t["notes"].append("The dataset names two keys (%s); the first is used." % r[7])
        write_song(lab, t)
        n += 1
    return {"converted": n, "skipped": skipped, "fields": ["keys"]}


# ---- mshoxxDB ----------------------------------------------------------------------------------------------
class MidiMap:
    def __init__(self, tpb, tempos, sigs):
        self.tpb, self.tempos, self.sigs = tpb, tempos, sigs   # tempos: [(tick, us/beat)]; sigs: [(tick, num, den)]
        self._cum = []
        t, last_tick, last_us = 0.0, 0, 500000
        for tick, us in tempos:
            t += (tick - last_tick) * last_us / 1e6 / tpb
            self._cum.append((tick, t, us))
            last_tick, last_us = tick, us
        if not self._cum or self._cum[0][0] > 0:
            self._cum.insert(0, (0, 0.0, 500000))

    def seconds(self, tick):
        base = max((c for c in self._cum if c[0] <= tick), key=lambda c: c[0])
        return base[1] + (tick - base[0]) * base[2] / 1e6 / self.tpb

    def ticks(self, sec):
        base = max((c for c in self._cum if c[1] <= sec + 1e-9), key=lambda c: c[1])
        return base[0] + (sec - base[1]) * 1e6 * self.tpb / base[2]

    def bpm_at(self, tick):
        base = max((c for c in self._cum if c[0] <= tick), key=lambda c: c[0])
        return 60e6 / base[2]


def midi_map(path):
    import mido
    m = mido.MidiFile(path)
    tempos, sigs = {}, {}
    for tr in m.tracks:
        tick = 0
        for msg in tr:
            tick += msg.time
            if msg.type == "set_tempo":
                tempos[tick] = msg.tempo
            elif msg.type == "time_signature":
                sigs[tick] = (msg.numerator, msg.denominator)
    return MidiMap(m.ticks_per_beat, sorted(tempos.items()), sorted((k, v[0], v[1]) for k, v in sigs.items()))


def _tempo_segments(mp, end):
    ev = []
    for tick, us in mp.tempos:
        bpm = 60e6 / us
        if ev and abs(ev[-1][1] - bpm) < 1e-9:
            continue
        ev.append((mp.seconds(tick), bpm))
    if not ev or ev[0][0] > 0:
        ev.insert(0, (0.0, 120.0))
    segs, i, n = [], 0, len(ev)
    while i < n:
        j = i
        while j + 1 < n and ev[j + 1][0] - ev[j][0] < 1.0:
            j += 1
        if j - i >= 2:                                   # a ramp: three or more events a moment apart
            segs.append({"start": round(ev[i][0], 4), "end": round(ev[j][0], 4), "bpm": round(ev[i][1], 3),
                         "bpmEnd": round(ev[j][1], 3)})
            i = j
            if i == n - 1:
                segs.append({"start": round(ev[i][0], 4), "end": round(end, 4), "bpm": round(ev[i][1], 3),
                             "bpmEnd": round(ev[i][1], 3)})
                break
            continue
        nxt = ev[i + 1][0] if i + 1 < n else end
        segs.append({"start": round(ev[i][0], 4), "end": round(nxt, 4), "bpm": round(ev[i][1], 3),
                     "bpmEnd": round(ev[i][1], 3)})
        i += 1
    return [s for s in segs if s["end"] > s["start"]]


def midi_grid(mp, end_seconds):
    """Tempo and meter segments, beats and downbeats from a MIDI tempo map, up to end_seconds."""
    end_tick = mp.ticks(end_seconds)
    sigs = list(mp.sigs) or [(0, 4, 4)]
    if sigs[0][0] > 0:
        sigs.insert(0, (0, 4, 4))
    beats, downs, meter = [], [], []
    for idx, (tick0, num, den) in enumerate(sigs):
        seg_end = sigs[idx + 1][0] if idx + 1 < len(sigs) else end_tick
        bar = num * mp.tpb * 4.0 / den
        compound = den == 8 and num % 3 == 0 and num > 3
        beat = mp.tpb * 1.5 if compound else mp.tpb * 4.0 / den
        meter.append({"start": round(mp.seconds(tick0), 4), "beatsPerBar": num, "beatUnit": den})
        b = tick0
        while b < seg_end - 1e-6 and b < end_tick - 1e-6:
            downs.append(round(mp.seconds(b), 4))
            k = 0
            while k * beat < bar - 1e-6 and b + k * beat < min(seg_end, end_tick) - 1e-6:
                beats.append(round(mp.seconds(b + k * beat), 4))
                k += 1
            b += bar
    return _tempo_segments(mp, end_seconds), meter, beats, downs


def midi_onsets(path, mp):
    import mido
    ts = set()
    for tr in mido.MidiFile(path).tracks:
        tick = 0
        for msg in tr:
            tick += msg.time
            if msg.type == "note_on" and msg.velocity > 0:
                ts.add(round(mp.seconds(tick), 4))
    return sorted(ts)


def msx_role(name):
    if name.startswith("drums"):
        return "drums"
    if name.startswith("bass"):
        return "bass"
    if name.startswith(("mel", "beep", "glitchy", "bingbing", "toypiano", "stars")):
        return "synth"
    return "other"


def run_msx(lab, force=False):
    root = ensure_unpacked(lab, "mshoxxdb", "mshoxxdb/mshoxxDB_v1.2.zip")
    rows = list(csv.DictReader(open(os.path.join(root, "metadata.csv"), encoding="utf-8")))
    out = {"converted": 0, "fields": ["tempo", "meter", "beats", "downbeats", "onsets"]}
    for r in rows:
        title, ver = r["title"], r["version"]
        folder = os.path.join(root, "%s_v%s" % (title, ver))
        base = "%s_v%s" % (title, ver)
        mix = os.path.join(folder, base + ".flac")
        if not os.path.exists(mix):
            continue
        sid = "msx-" + r["piece_id"]
        songdir = os.path.join(lab, "songs", sid)
        dur = labio.info(mix)["seconds"]
        link_audio(mix, os.path.join(songdir, "mix.flac"))
        stems, mids = {}, {}
        for fn in sorted(os.listdir(folder)):
            if fn.endswith(".flac") and fn != base + ".flac":
                key = fn[len(base) + 1:-5]
                link_audio(os.path.join(folder, fn), os.path.join(songdir, "stems", key + ".flac"))
                stems[key] = {"file": "stems/%s.flac" % key, "role": msx_role(key), "label": key}
                if os.path.exists(os.path.join(folder, base + "_" + key + ".mid")):
                    mids[key] = os.path.join(folder, base + "_" + key + ".mid")
        t = base_truth(sid, title.replace("_", " "), "CC BY-NC-SA 4.0", "score", dur, "mix.flac", stems)
        if mids:
            mp = midi_map(next(iter(mids.values())))
            tempo, meter, beats, downs = midi_grid(mp, dur)
            t["tempo"], t["meter"], t["beats"], t["downbeats"] = tempo, meter, beats, downs
            t["onsets"] = {k: midi_onsets(p, midi_map(p)) for k, p in mids.items()}
            t["provenance"].update({k: "published" for k in ("tempo", "meter", "beats", "downbeats", "onsets")})
            t["notes"] += ["Tempo, meter, beats and downbeats are read from the MIDI tempo map, which the dataset says "
                           "matches the mixture. Six-eight style bars place beats on the dotted quarter.",
                           "Onsets are MIDI note starts of the stems that have a MIDI file."]
        else:
            t["tempo"] = [{"start": 0, "end": dur, "bpm": float(r["bpm_min"]), "bpmEnd": float(r["bpm_max"])}]
            t["provenance"]["tempo"] = "published"
        write_song(lab, t)
        out["converted"] += 1
    return out


# ---- r5: one mshoxxDB piece ---------------------------------------------------------------------------------
def run_r5(lab, force=False):
    root = ensure_unpacked(lab, "mshoxxdb", "mshoxxdb/mshoxxDB_v1.2.zip")
    folder = os.path.join(root, "Ches_v1")
    if not os.path.exists(os.path.join(lab, "songs", "msx-ms_004", "truth.json")):
        run_msx(lab)
    base = json.load(open(os.path.join(lab, "songs", "msx-ms_004", "truth.json")))
    raw = {fn[len("Ches_v1_"):-5]: os.path.join(folder, fn) for fn in sorted(os.listdir(folder))
           if fn.endswith(".flac") and fn != "Ches_v1.flac"}
    extra = {k: base[k] for k in ("tempo", "meter", "beats", "downbeats", "onsets") if k in base}
    extra["provenance"] = {k: "published" for k in extra}
    notes = ["mshoxxDB piece 004 'Ches': twelve stems, a tempo ramp from 137 down to 100 BPM, MIDI for nine of them.",
             "Tempo, beats and downbeats come from the MIDI tempo map; onsets are MIDI note starts.",
             "The mix is the dataset's own and is not an exact sum of the stems (limiting and side-chain compression).",
             "Sections are not marked yet."]
    return build_core(lab, "r5-ches", "Ches (mshoxxDB)", "CC BY-NC-SA 4.0", "score", raw,
                      mix_path=os.path.join(folder, "Ches_v1.flac"), groups=load_groups()["ms_004"], extra=extra,
                      notes=notes, force=force)


# ---- sections nobody published --------------------------------------------------------------------------------------
# Read from stem levels every few seconds and never heard, before any detector's answer was looked at. (start, label, group).
READ_SECTIONS = {
    "r6": [(0, "soft opening", "A"), (11, "full orchestra", "B"), (28, "quiet strings", "C"), (83, "full orchestra", "B"),
           (108, "soft strings and winds", "D"), (123, "full orchestra", "B"), (169, "quiet winds and brass", "E"),
           (250.5, "quiet strings", "C")],
    "r7": [(0, "drone", "A")],     # no change of level, colour or layer worth a section: every boundary given is a false one
    "r9": [(0, "intro", "I"), (6.9, "verse", "A"), (34.4, "verse with bass", "A"), (49.5, "link", "L"),
           (54.3, "verse, full band", "A"), (82.4, "chorus", "C"), (98.0, "link", "L"), (102.7, "verse with solo", "A"),
           (130.4, "chorus", "C"), (160.0, "link", "L"), (162.2, "verse", "A"), (171.8, "outro", "O")],
    "r11": [(2.85, "groove", "A"), (14.14, "theme", "B"), (25.44, "brass", "C"), (36.73, "theme, full", "B"),
            (46.6, "brass", "C"), (56.4, "calm theme", "E"), (66.3, "calm, no guitar", "F"), (81.8, "theme", "B"),
            (92.9, "noise", "D"), (104.5, "brass and noise", "C"), (115.8, "theme, full", "B"), (125.6, "brass", "C"),
            (135.5, "calm theme", "E"), (145.4, "calm, no guitar", "F")],
    "r8": [(0, "intro", "I"), (3.87, "groove", "A"), (19.35, "verse", "B"), (50.32, "verse, fuller", "C"),
           (81.29, "chorus", "D"), (116.13, "verse", "B"), (147.10, "bridge", "E"), (178.06, "chorus", "D"),
           (212.90, "bridge", "E"), (228.39, "chorus", "D"), (259.35, "outro", "I")],
}


def read_sections(name):
    """A build_core `extra` pair: the marked sections up to the song's end, and their provenance."""
    def make(duration):
        marks, out, seen = READ_SECTIONS[name], [], {}
        for i, (start, label, group) in enumerate(marks):
            end = marks[i + 1][0] if i + 1 < len(marks) else duration
            out.append({"start": start, "end": round(end, 4), "label": label, "group": group, "occurrence": seen.get(group, 0)})
            seen[group] = seen.get(group, 0) + 1
        return out
    return make


# ---- r6 The Spheres excerpt, r7 Ghostly Ambience, r8 Living Room Floor ----------------------------------------------
SPHERES_CUT = (310.0, 284.0)     # start, length in seconds: wide dynamics (about 27 dB between quiet and loud), cut at quiet points


def spheres_key(fn):
    return re.sub(r"[^a-z0-9]+", "_", os.path.splitext(fn)[0].lower()).strip("_")


def lrf_key(fn):
    n = os.path.splitext(fn)[0]
    n = n[len("vasas-lrf-"):] if n.startswith("vasas-lrf-") else n
    n = n[:-len("-full")] if n.endswith("-full") else n
    return re.sub(r"[^a-z0-9]+", "_", n.lower()).strip("_")


def run_r6(lab, force=False):
    root = ensure_unpacked(lab, "spheres", "spheres/TheSpheresDataset-StereoMix.zip")
    src = os.path.join(root, "TheSpheresDataset-StereoMix", "TheSpheres_data", "Tchaikovsky", "StereoMix")
    cutdir = os.path.join(lab, "unpacked", "spheres-cut")
    shutil.rmtree(cutdir, ignore_errors=True)
    os.makedirs(cutdir)
    raw = {}
    for fn in sorted(os.listdir(src)):
        if fn.endswith(".flac"):
            k = spheres_key(fn)
            labio.cut_excerpt(os.path.join(src, fn), os.path.join(cutdir, k + ".wav"), *SPHERES_CUT)
            raw[k] = os.path.join(cutdir, k + ".wav")
    notes = ["Excerpt of the dataset's Tchaikovsky piece (the dataset gives no movement title): seconds %.0f to %.0f of "
             "the full-length stems, chosen for wide dynamics (about 27 dB between its quiet and loud seconds) and cut "
             "at quiet points." % (SPHERES_CUT[0], SPHERES_CUT[0] + SPHERES_CUT[1]),
             "Stems are the dataset's stereo instrument lines with natural bleed; no tempo, key or sections are published.",
             "Sections are read from the stems' levels, not heard; events are not marked."]
    r = build_core(lab, "r6-spheres", "The Spheres, Tchaikovsky excerpt", "CC BY-SA 4.0", "tune", raw, mix_path=None,
                   groups=load_groups()["r6"], notes=notes, force=force,
                   extra={"sections": read_sections("r6"), "provenance": {"sections": "read"}})
    shutil.rmtree(cutdir, ignore_errors=True)
    return r


def run_r7(lab, force=False):
    raw = {}
    for i, z in enumerate(("doxent_-_Ghostly_Ambience.zip", "doxent_-_Ghostly_Ambience_1.zip"), 1):
        d = ensure_unpacked(lab, "ghostly-%d" % i, "ghostly-ambience/" + z)
        for dp, _, fns in os.walk(d):
            for fn in fns:
                if fn.endswith(".flac"):
                    raw["layer%d" % i] = os.path.join(dp, fn)
    notes = ["Two long layers from the maker's download, the two the page names 'Ambience1' and 'Ambience2'. The page also "
             "offers a finished MP3, dry samples and a sample; none were downloaded.",
             "No tempo, key, sections or events are published. Read from the levels, it is one steady section (not heard)."]
    return build_core(lab, "r7-ghostly", "Ghostly Ambience", "CC BY 3.0", "tune", raw, mix_path=None,
                      roles={k: "other" for k in raw}, notes=notes, force=force,
                      extra={"sections": read_sections("r7"), "provenance": {"sections": "read"}})


def run_r8(lab, force=False):
    d = os.path.join(lab, "downloads", "living-room-floor")
    raw = {lrf_key(fn): os.path.join(d, fn) for fn in sorted(os.listdir(d)) if fn.endswith(".wav")}
    notes = ["Twelve full-length stems; the upload has no mix. Tempo (124 BPM) is from the uploader's description.",
             "Sections are read from the stems' levels, not heard; events are not marked."]
    extra = {"provenance": {"tempo": "published", "sections": "read"}, "sections": read_sections("r8"),
             "tempo": lambda d: [{"start": 0, "end": round(d, 4), "bpm": 124.0, "bpmEnd": 124.0}]}
    return build_core(lab, "r8-living-room-floor", "Living Room Floor", "CC BY 3.0", "tune", raw, mix_path=None,
                      groups=load_groups()["r8"], notes=notes, force=force,
                      extra=extra)


# ---- r9 Take On The Seas (rock), r10 Letting You (industrial rock), r11 Eat My Shorts (experimental) --------------------
def loose_key(fn):
    return re.sub(r"[^a-z0-9]+", "_", os.path.splitext(fn)[0].lower()).strip("_")


def run_r9(lab, force=False):
    d = os.path.join(lab, "downloads", "albumdb", "stems_mixed")
    raw = {loose_key(fn): os.path.join(d, fn) for fn in sorted(os.listdir(d)) if fn.endswith(".wav")}
    notes = ["AlbumDB, song 07. No tempo, key, beats or sections are published.",
             "Sections are read from the stems' levels, not heard; events are not marked."]
    return build_core(lab, "r9-take-on-the-seas", "Take On The Seas (AlbumDB)", "CC BY 4.0", "tune", raw,
                      groups=load_groups()["r9"], notes=notes, force=force,
                      extra={"sections": read_sections("r9"), "provenance": {"sections": "read"}})


# The markers of the maker's own MIDI file. Its bars are 4/4 at 659.341 ms a beat from zero, where every stem starts.
LETTING_YOU = {"beat": 0.659341, "end": 232.09, "marks": [
    (2.637, "intro", "I"), (7.912, "modular", "M"), (29.011, "verse", "V"), (39.560, "verse b", "B"), (50.110, "chorus", "C"),
    (71.209, "drop", "D"), (76.484, "modular", "M"), (87.033, "verse", "V"), (97.582, "verse b", "B"),
    (108.132, "chorus", "C"), (129.231, "middle eight", "E"), (139.780, "verse", "V"), (150.330, "chorus", "C"),
    (171.429, "outro", "O")]}


def run_r10(lab, force=False):
    d = os.path.join(lab, "unpacked", "nin", "Letting You Multi-Tracks", "Audio FIles")
    raw = {loose_key(fn).replace("lettingu_", ""): os.path.join(d, fn) for fn in sorted(os.listdir(d)) if fn.endswith(".flac")}
    READ_SECTIONS["r10"] = LETTING_YOU["marks"]
    beat, end = LETTING_YOU["beat"], LETTING_YOU["end"]
    beats = [round(k * beat, 4) for k in range(4, int(end / beat) + 1)]
    sections = lambda duration: read_sections("r10")(end)
    extra = {"tempo": [{"start": 0, "end": end, "bpm": 91.0, "bpmEnd": 91.0}],
             "meter": [{"start": 0, "beatsPerBar": 4, "beatUnit": 4}], "beats": beats, "downbeats": beats[::4],
             "sections": sections,
             "provenance": {k: "published" for k in ("tempo", "meter", "beats", "downbeats", "sections")}}
    notes = ["Tempo, metre and sections are from the maker's readme and MIDI markers; beats are its MIDI grid.",
             "Non-commercial: scored only."]
    return build_core(lab, "r10-letting-you", "Letting You (multitrack release)", "CC BY-NC-SA 3.0 US", "score", raw,
                      roles={"drums": "drums", "bass": "bass", "bv": "vocal", "lv": "vocal", "stabsynth": "synth",
                             "outrosynth": "synth", "drone": "synth"}, notes=notes, force=force, extra=extra)


def run_r11(lab, force=False):
    d = os.path.join(lab, "downloads", "freeharmonics")
    raw = {loose_key(fn.split(" - ")[-1]): os.path.join(d, fn) for fn in sorted(os.listdir(d)) if fn.endswith(".mp3")}
    extra = {"tempo": lambda s: [{"start": 0, "end": round(s, 4), "bpm": 170.0, "bpmEnd": 170.0}],
             "sections": read_sections("r11"), "provenance": {"tempo": "published", "sections": "read"}}
    notes = ["Ten MP3 stems with one start; tempo from their file names.",
             "Sections are read from the stems' levels, not heard; events are not marked."]
    return build_core(lab, "r11-eat-my-shorts", "Eat My Shorts", "CC BY 3.0", "tune", raw,
                      groups=load_groups()["r11"], notes=notes, force=force, extra=extra)


# ---- JazzSAMBA ---------------------------------------------------------------------------------------------------
def _csv_rows(text):
    return list(csv.DictReader(text.splitlines()))


def _num(v):
    try:
        return float(v)
    except (TypeError, ValueError):
        return None


def jazz_fields(song, bars_text, chords_text, sections_text, solos_text, duration):
    """Truth fields from one take's annotation tables. `song` is the catalog row."""
    bars = [b for b in _csv_rows(bars_text) if _num(b["start_time"]) is not None]
    num = int(float(song["time_signature_numerator"]))
    den = int(float(song["time_signature_denominator"]))
    real = [b for b in bars if int(float(b["measure"])) >= 1]       # bar 0, measure 0, is the lead-in
    t = {"downbeats": [], "beats": [], "tempo": []}
    for b in real:
        a, e = float(b["start_time"]), float(b["end_time"])
        t["downbeats"].append(round(a, 4))
        t["beats"] += [round(a + (e - a) * i / num, 4) for i in range(num)]
        bpm = 60.0 * num / (e - a) * (4.0 / den) if den else 0
        cur = t["tempo"][-1] if t["tempo"] else None
        if cur and abs(bpm - cur["bpm"]) / cur["bpm"] < 0.02:
            cur["end"] = round(e, 4)
            cur["_n"] += 1
            cur["_sum"] += bpm
        else:
            t["tempo"].append({"start": round(a, 4), "end": round(e, 4), "bpm": bpm, "bpmEnd": bpm, "_n": 1, "_sum": bpm})
    for seg in t["tempo"]:
        seg["bpm"] = seg["bpmEnd"] = round(seg["_sum"] / seg["_n"], 3)
        del seg["_n"], seg["_sum"]
    if real:
        t["meter"] = [{"start": round(float(real[0]["start_time"]), 4), "beatsPerBar": num, "beatUnit": den}]
    k = key_of(song.get("key_signature"))
    if k:
        t["keys"] = [{"start": 0, "end": round(duration, 4), "tonic": k[0], "mode": k[1]}]
    chords = []
    for c in _csv_rows(chords_text):
        a, e = _num(c.get("start_time")), _num(c.get("end_time"))
        if a is None or e is None or e <= a:
            continue
        lab = "N" if c.get("is_no_chord") == "True" else c["chord"]
        chords.append({"start": round(a, 4), "end": round(e, 4), "label": lab})
    t["chords"] = chords
    occ, sections = {}, []
    for r in _csv_rows(sections_text):
        a, e = _num(r.get("start_time")), _num(r.get("end_time"))
        if a is None or e is None or e <= a:
            continue
        bottom = r.get("bottom_level_section")
        g = bottom if bottom and bottom != "NA" else r["top_level_section"]
        sections.append({"start": round(a, 4), "end": round(e, 4), "label": r["section"].lower(), "group": g,
                         "occurrence": occ.get(g, 0)})
        occ[g] = occ.get(g, 0) + 1
    t["sections"] = sections
    t["soloists"] = [{"start": round(float(r["start_time"]), 4), "end": round(float(r["end_time"]), 4),
                      "instrument": r["instrument"]} for r in _csv_rows(solos_text) if _num(r.get("start_time")) is not None]
    return t


def jazz_role(name):
    if name.startswith("drums"):
        return "drums"
    return "bass" if name.startswith("bass") else "other"


JAZZ_PROV = ("tempo", "meter", "beats", "downbeats", "keys", "chords", "sections", "soloists")
JAZZ_NOTES = ["Bars, chords, sections and soloists are the dataset's annotations; beats are the bars divided evenly by "
              "the written numerator, and tempo is read from bar lengths. Key is the written key of the standard.",
              "Bar 0 (measure 0) is a lead-in and gives no downbeat. Section group is the form letter (A, B, C) or the "
              "section name."]


def _jazz_take(lab, row, take_dir):
    ann = os.path.join(take_dir, "annotations")
    rd = lambda n: open(os.path.join(ann, n), encoding="utf-8").read()
    mix = os.path.join(take_dir, "mixture.flac")
    dur = labio.info(mix)["seconds"]
    return (jazz_fields(row, rd("bars.csv"), rd("chords.csv"), rd("sections.csv"), rd("soloists.csv"), dur), mix, dur)


def _jazz_stems(take_dir):
    return {os.path.splitext(f)[0]: os.path.join(take_dir, f) for f in sorted(os.listdir(take_dir))
            if f.endswith(".flac") and f != "mixture.flac"}


def run_jazz(lab, force=False):
    root = ensure_unpacked(lab, "jazz", "jazzsamba/JazzSAMBA-async.zip")
    cat = ensure_unpacked(lab, "jazz-catalog", "jazzsamba/JazzSAMBA-catalog.zip")
    rows = {r["song_subdir_basename"]: r for r in csv.DictReader(open(os.path.join(cat, "songs.csv"), encoding="utf-8"))}
    n = 0
    for sub in sorted(os.listdir(os.path.join(root, "async", "songs"))):
        row = rows.get(sub)
        if not row:
            continue
        for take, suffix in (("preferred", ""), ("alternate", "-alt")):
            td = os.path.join(root, "async", "songs", sub, take)
            if not os.path.exists(os.path.join(td, "annotations", "bars.csv")):
                continue
            sid = "jazz-%02d%s" % (int(row["song_id"]), suffix)
            fields, mix, dur = _jazz_take(lab, row, td)
            songdir = os.path.join(lab, "songs", sid)
            link_audio(mix, os.path.join(songdir, "mix.flac"))
            stems = {}
            for k, p in _jazz_stems(td).items():
                link_audio(p, os.path.join(songdir, "stems", k + ".flac"))
                stems[k] = {"file": "stems/%s.flac" % k, "role": jazz_role(k), "label": k.replace("_", " ")}
            t = base_truth(sid, "%s (%s take)" % (row["title"], take), "CC BY-NC-SA 4.0", "score", dur, "mix.flac", stems)
            t.update(fields)
            t["provenance"].update({k: "published" for k in JAZZ_PROV})
            t["notes"] += JAZZ_NOTES
            write_song(lab, t)
            n += 1
    return {"converted": n, "fields": list(JAZZ_PROV)}


def run_r4(lab, force=False):
    root = ensure_unpacked(lab, "jazz", "jazzsamba/JazzSAMBA-async.zip")
    cat = ensure_unpacked(lab, "jazz-catalog", "jazzsamba/JazzSAMBA-catalog.zip")
    row = [r for r in csv.DictReader(open(os.path.join(cat, "songs.csv"), encoding="utf-8"))
           if r["song_subdir_basename"] == "41-take_five"][0]
    td = os.path.join(root, "async", "songs", "41-take_five", "preferred")
    fields, mix, _ = _jazz_take(lab, row, td)
    raw = _jazz_stems(td)
    extra = dict(fields)
    extra["provenance"] = {k: "published" for k in JAZZ_PROV}
    return build_core(lab, "r4-take-five", "Take Five (JazzSAMBA, preferred take)", "CC BY-NC-SA 4.0", "score", raw,
                      mix_path=mix, roles={k: jazz_role(k) for k in raw}, extra=extra, notes=JAZZ_NOTES, force=force)


SETS = {"eif": run_eif, "cand": run_cand, "aam": run_aam, "gs": run_gs, "msx": run_msx, "r4": run_r4, "jazz": run_jazz, "r5": run_r5, "r6": run_r6, "r7": run_r7, "r8": run_r8,
        "r9": run_r9, "r10": run_r10, "r11": run_r11}


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    force = "--force" in argv
    argv = [a for a in argv if a != "--force"]
    lab, what = argv[0], argv[1:]
    todo = list(SETS) if what in (["all"], []) else what
    for w in todo:
        print("==", w)
        res = SETS[w](lab, force)
        print(json.dumps(res, indent=1, default=str))
    return 0


if __name__ == "__main__":
    sys.exit(main())
