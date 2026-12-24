#!/usr/bin/env python3
"""The independent check of the generated songs.   python3 tools/music_lab/generate/check_songs.py DIR

Reads ONLY the WAV files and truth.json (and index.json for the hashes); it imports nothing from the generator and
knows no note list. Per song it checks: the format (required fields, spans in range and ordered, enum values, the
licence/use rule), that the stems sum to the mix, that each written onset shows an energy rise in its stem within
5 ms (and that no strong rise goes unlisted), that `activity` matches where each stem is and is not silent, that
tempo matches beat spacing, that key matches a chroma estimate of the harmonic stems, that events agree with the
audio, and that relations hold in the written onsets and spans. Exits 1 on any failure, naming song, field, time.
"""
import hashlib
import json
import struct
import sys
from pathlib import Path

import numpy as np

RATE = 48000
EVENT_TYPES = {"build", "drop", "break", "entrance", "exit", "silence"}
REL_TYPES = {"together", "alternating", "same grid", "unrelated"}
USES = {"tune", "score", "holdout"}
PROVENANCE = {"generated", "published", "rule", "read", "heard"}
TONICS = ["C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"]
HARMONIC_ROLES = {"bass", "harmony", "melody", "pad"}
REQUIRED = ["format", "version", "id", "title", "origin", "use", "licence", "durationSeconds", "audio", "tempo",
            "meter", "beats", "downbeats", "sections", "events", "activity", "onsets", "provenance", "notes"]
SILENCE_LEVEL = 1e-3      # -60 dB RMS
BRIDGE = 2.0
KRUMHANSL_MAJOR = [6.35, 2.23, 3.48, 2.33, 4.38, 4.09, 2.52, 5.19, 2.39, 3.66, 2.29, 2.88]
KRUMHANSL_MINOR = [6.33, 2.68, 3.52, 5.38, 2.60, 3.53, 2.54, 4.75, 3.98, 2.69, 3.34, 3.17]


def read_wav(path):
    b = Path(path).read_bytes()
    if b[:4] != b"RIFF" or b[8:12] != b"WAVE":
        raise ValueError("not a WAV file")
    pos, fmt, data = 12, None, None
    while pos + 8 <= len(b):
        cid, size = b[pos:pos + 4], struct.unpack("<I", b[pos + 4:pos + 8])[0]
        body = b[pos + 8:pos + 8 + size]
        if cid == b"fmt ":
            fmt = struct.unpack("<HHIIHH", body[:16])
        elif cid == b"data":
            data = body
        pos += 8 + size + (size & 1)
    if fmt is None or data is None:
        raise ValueError("no fmt or data chunk")
    tag, ch, rate, _, _, bits = fmt
    if tag != 3 or bits != 32:
        raise ValueError("not float32 WAV")
    return np.frombuffer(data, dtype="<f4").reshape(-1, ch), rate


class Fails:
    def __init__(self, song):
        self.song, self.items = song, []

    def __call__(self, field, msg, t=None):
        where = "" if t is None else " t=%.4f s" % t
        self.items.append("FAIL %s %s%s: %s" % (self.song, field, where, msg))


def is_num(x):
    return isinstance(x, (int, float)) and not isinstance(x, bool) and np.isfinite(x)


def check_format(T, fail, dur):
    for k in REQUIRED:
        if k not in T:
            fail(k, "required field missing")
    if T.get("format") != "avgen-music-lab-truth" or T.get("version") != 1:
        fail("format", "format/version is not avgen-music-lab-truth v1")
    if T.get("origin") not in ("generated", "real"):
        fail("origin", "not generated or real")
    if T.get("use") not in USES:
        fail("use", "not one of %s" % sorted(USES))
    lic = str(T.get("licence", ""))
    if not lic:
        fail("licence", "empty")
    if T.get("origin") == "generated" and (lic != "ours" or T.get("use") != "tune"):
        fail("licence", "a generated song must have licence 'ours' and use 'tune' (got %r, %r)" % (lic, T.get("use")))
    low = lic.lower()
    if lic != "ours" and ("nc" in low.replace("-", " ").split() or "non" in low or "noncommercial" in low) \
            and T.get("use") != "score":
        fail("licence", "a non-commercial licence %r must have use 'score'" % lic)
    for k, v in (T.get("provenance") or {}).items():
        if v not in PROVENANCE:
            fail("provenance.%s" % k, "unknown provenance %r" % v)
    for k in ("tempo", "meter", "beats", "downbeats", "sections", "events"):
        if k in T and not isinstance(T[k], list):
            fail(k, "must be a list")
    # sections
    prev_end, seen = 0.0, {}
    for i, s in enumerate(T.get("sections", []) or []):
        f = "sections[%d]" % i
        if not (is_num(s.get("start")) and is_num(s.get("end"))) or not 0 <= s["start"] < s["end"] <= dur + 1e-3:
            fail(f, "span not in range", s.get("start") if is_num(s.get("start")) else None)
            continue
        if abs(s["start"] - prev_end) > 1e-3:
            fail(f, "sections are not contiguous and ordered (previous ended %.4f)" % prev_end, s["start"])
        prev_end = s["end"]
        if not isinstance(s.get("label"), str) or s["label"] != s["label"].lower():
            fail(f, "label must be lower case text", s["start"])
        if "group" not in s or "occurrence" not in s:
            fail(f, "group and occurrence required", s["start"])
        else:
            if s["occurrence"] != seen.get(s["group"], 0):
                fail(f, "occurrence %r of group %r out of order" % (s["occurrence"], s["group"]), s["start"])
            seen[s["group"]] = seen.get(s["group"], 0) + 1
    if T.get("sections") and abs(prev_end - dur) > 1e-3:
        fail("sections", "do not end at the duration (%.4f vs %.4f)" % (prev_end, dur), prev_end)
    # keys
    prev_end = 0.0
    for i, k in enumerate(T.get("keys", []) or []):
        f = "keys[%d]" % i
        if k.get("tonic") not in TONICS or k.get("mode") not in ("major", "minor"):
            fail(f, "tonic/mode not in the enum: %r %r" % (k.get("tonic"), k.get("mode")))
        if not (is_num(k.get("start")) and is_num(k.get("end"))) or not 0 <= k["start"] < k["end"] <= dur + 1e-3 \
                or k["start"] < prev_end - 1e-3:
            fail(f, "span not in range or not ordered")
        else:
            prev_end = k["end"]
    # chords
    prev_end = 0.0
    for i, c in enumerate(T.get("chords", []) or []):
        f = "chords[%d]" % i
        if not (is_num(c.get("start")) and is_num(c.get("end"))) or not 0 <= c["start"] < c["end"] <= dur + 1e-3 \
                or c["start"] < prev_end - 1e-3:
            fail(f, "span not in range or not ordered")
        else:
            prev_end = c["end"]
        lab = c.get("label", "")
        if not (isinstance(lab, str) and ":" in lab and lab.split(":")[0] in TONICS):
            fail(f, "label %r is not ROOT:quality" % lab, c.get("start"))
    # events
    for i, e in enumerate(T.get("events", []) or []):
        f = "events[%d]" % i
        if e.get("type") not in EVENT_TYPES:
            fail(f, "type %r not in the enum" % e.get("type"))
        if not (is_num(e.get("start")) and is_num(e.get("end"))) or not 0 <= e["start"] <= e["end"] <= dur + 1e-3:
            fail(f, "span not in range")
        if "ambiguous" in e and not isinstance(e["ambiguous"], bool):
            fail(f, "ambiguous must be true or false")
        for sname in e.get("stems", []):
            if sname not in T["audio"]["stems"]:
                fail(f, "names unknown stem %r" % sname, e.get("start"))
    # relations
    for i, r in enumerate(T.get("relations", []) or []):
        f = "relations[%d]" % i
        if r.get("type") not in REL_TYPES:
            fail(f, "type %r not in the enum" % r.get("type"))
        for side in ("a", "b"):
            if r.get(side) not in T["audio"]["stems"]:
                fail(f, "%s names unknown stem %r" % (side, r.get(side)))
        if "lagMs" in r and not is_num(r["lagMs"]):
            fail(f, "lagMs not a number")
    # tempo / meter shapes
    for i, s in enumerate(T.get("tempo", []) or []):
        if not all(is_num(s.get(k)) for k in ("start", "end", "bpm", "bpmEnd")) or s["bpm"] <= 0 or s["bpmEnd"] <= 0 \
                or not 0 <= s["start"] < s["end"] <= dur + 1e-3:
            fail("tempo[%d]" % i, "needs start < end in range and positive bpm and bpmEnd")
    for i, m in enumerate(T.get("meter", []) or []):
        if not (isinstance(m.get("beatsPerBar"), int) and m["beatsPerBar"] > 0 and m.get("beatUnit") in (1, 2, 4, 8, 16, 32)
                and is_num(m.get("start"))):
            fail("meter[%d]" % i, "needs integer beatsPerBar, beatUnit a power of two, start")


def energy_cumsum(x):
    e = x[:, 0].astype(np.float64) ** 2 + x[:, 1].astype(np.float64) ** 2
    return np.concatenate([[0.0], np.cumsum(e)])


def onset_has_rise(cs, n, s):
    """Within +-5 ms of sample s is there a moment where the next 5 ms hold at least 3x the energy of the last 5 ms?"""
    w = 240
    a = s + np.arange(-w, w + 1, 12)
    pre = (cs[np.clip(a, 0, n)] - cs[np.clip(a - w, 0, n)]) / w
    post = (cs[np.clip(a + w, 0, n)] - cs[np.clip(a, 0, n)]) / w
    return bool(np.any((post > 1e-10) & (post >= 3.0 * pre)))


def stray_rises(cs, n, truth):
    """Strong rises with no listed onset near them: 20 ms holding 10x the energy of the 20 ms before AND 2x the loudest
    20 ms of the 150 ms before (so the beating of a held, detuned note is not mistaken for a new note)."""
    w, hop = 960, 240
    idx = np.arange(w, n - w, hop)
    post = (cs[idx + w] - cs[idx]) / w
    pre = (cs[idx] - cs[idx - w]) / w
    ctx = np.zeros(len(idx))
    for k in range(4, 31):
        ctx[k:] = np.maximum(ctx[k:], post[:len(idx) - k])
    cand = idx[(post >= 10.0 * pre) & (post > 1e-5) & (post >= 2.0 * ctx)]
    out, i = [], 0
    while i < len(cand):
        j = i
        while j + 1 < len(cand) and cand[j + 1] - cand[j] <= 2400:
            j += 1
        lo, hi = cand[i] - 480, cand[j] + w + 480
        k = np.searchsorted(truth, lo)
        if k >= len(truth) or truth[k] > hi:
            out.append(cand[i])
        i = j + 1
    return out


def measured_spans(x):
    w = 2400
    blocks = len(x) // w
    e = (x[: blocks * w, 0].astype(np.float64) ** 2 + x[: blocks * w, 1].astype(np.float64) ** 2) / 2
    level = np.sqrt(e.reshape(blocks, w).mean(axis=1))
    act = level > SILENCE_LEVEL
    runs, start = [], None
    for b, a in enumerate(list(act) + [False]):
        if a and start is None:
            start = b
        elif not a and start is not None:
            runs.append([start * w / RATE, b * w / RATE])
            start = None
    out = []
    for r in runs:
        if out and r[0] - out[-1][1] < BRIDGE:
            out[-1][1] = r[1]
        else:
            out.append(r)
    return out


def chroma_key(mono, a, b):
    n = 16384
    seg = mono[int(a * RATE):int(b * RATE)]
    win = np.hanning(n)
    freqs = np.fft.rfftfreq(n, 1.0 / RATE)
    sel = (freqs >= 80) & (freqs <= 5000)
    pcs = (np.round(69 + 12 * np.log2(freqs[sel] / 440.0)).astype(int)) % 12
    acc, frames = np.zeros(12), 0
    for p in range(0, len(seg) - n, n // 2):
        fr = seg[p:p + n]
        if np.sqrt(np.mean(fr ** 2)) < 1e-3:
            continue
        mag = np.abs(np.fft.rfft(fr * win))[sel]
        tot = mag.sum()
        if tot <= 0:
            continue
        acc += np.bincount(pcs, weights=mag / tot, minlength=12)
        frames += 1
    if frames == 0:
        return None
    best, bscore = None, -2.0
    for mode, prof in (("major", KRUMHANSL_MAJOR), ("minor", KRUMHANSL_MINOR)):
        for t in range(12):
            ref = np.roll(prof, t)
            sc = float(np.corrcoef(acc, ref)[0, 1])
            if sc > bscore:
                best, bscore = (TONICS[t], mode), sc
    return best


def check_song(sdir):
    sdir = Path(sdir)
    sid = sdir.name
    fail = Fails(sid)
    try:
        T = json.loads((sdir / "truth.json").read_text())
    except Exception as ex:  # noqa: BLE001
        fail("truth.json", "unreadable: %s" % ex)
        return fail.items
    sid = T.get("id", sid)
    fail.song = sid
    dur = T.get("durationSeconds") if is_num(T.get("durationSeconds")) else 0.0
    check_format(T, fail, dur)
    if "audio" not in T or "stems" not in (T.get("audio") or {}):
        return fail.items
    # ---- audio files
    try:
        mix, rate = read_wav(sdir / T["audio"]["mix"])
    except Exception as ex:  # noqa: BLE001
        fail("audio.mix", "unreadable: %s" % ex)
        return fail.items
    if rate != RATE:
        fail("audio.mix", "sample rate %d is not 48000" % rate)
    n = len(mix)
    if abs(n / RATE - dur) > 0.002:
        fail("durationSeconds", "%.4f differs from the mix file length %.4f" % (dur, n / RATE))
    peak = float(np.abs(mix).max())
    if peak >= 0.98:
        fail("audio.mix", "peak %.4f is not under 0.98" % peak)
    stems, total = {}, np.zeros(mix.shape, np.float64)
    for k, v in T["audio"]["stems"].items():
        try:
            x, r = read_wav(sdir / v["file"])
        except Exception as ex:  # noqa: BLE001
            fail("audio.stems.%s" % k, "unreadable: %s" % ex)
            continue
        if x.shape != mix.shape or r != RATE:
            fail("audio.stems.%s" % k, "shape %s or rate differs from the mix %s" % (x.shape, mix.shape))
            continue
        stems[k] = x
        total += x
    if len(stems) == len(T["audio"]["stems"]):
        err = np.abs(total - mix).max(axis=1)
        if float(err.max()) > 1e-5:
            fail("sum", "stems do not sum to the mix: max error %.2e" % float(err.max()), float(np.argmax(err)) / RATE)
    cum = {k: energy_cumsum(x) for k, x in stems.items()}
    # ---- onsets
    for k, lst in (T.get("onsets") or {}).items():
        if k not in stems:
            fail("onsets.%s" % k, "stem does not exist")
            continue
        if not all(is_num(t) for t in lst) or any(b < a for a, b in zip(lst, lst[1:])) \
                or any(t < 0 or t > dur for t in lst):
            fail("onsets.%s" % k, "not an ordered list of times in range")
            continue
        miss = 0
        for t in lst:
            if not onset_has_rise(cum[k], n, int(round(t * RATE))):
                miss += 1
                if miss <= 5:
                    fail("onsets.%s" % k, "no energy rise within 5 ms of the written onset", t)
        if miss > 5:
            fail("onsets.%s" % k, "... and %d more written onsets with no rise" % (miss - 5))
        arr = np.array(lst) * RATE
        for s in stray_rises(cum[k], n, arr)[:5]:
            fail("onsets.%s" % k, "a strong energy rise with no onset listed", s / RATE)
    # ---- activity
    for k, spans in (T.get("activity") or {}).items():
        if k not in stems:
            fail("activity.%s" % k, "stem does not exist")
            continue
        got = measured_spans(stems[k])
        if len(got) != len(spans):
            fail("activity.%s" % k, "truth has %d spans, the audio has %d (audio: %s)"
                 % (len(spans), len(got), [[round(a, 2), round(b, 2)] for a, b in got]), spans[0][0] if spans else 0)
            continue
        for (a, b), (ga, gb) in zip(spans, got):
            if abs(a - ga) > 0.5 or abs(b - gb) > 0.8:
                fail("activity.%s" % k, "span [%.3f, %.3f) but the audio is active [%.3f, %.3f)" % (a, b, ga, gb), a)
    # ---- tempo, beats, meter
    check_tempo(T, fail, dur)
    # ---- keys
    harm = [stems[k] for k, v in T["audio"]["stems"].items() if v.get("role") in HARMONIC_ROLES and k in stems]
    if T.get("keys") and harm:
        mono = sum(h.astype(np.float64).mean(axis=1) for h in harm)
        for i, kk in enumerate(T["keys"]):
            if not (is_num(kk.get("start")) and is_num(kk.get("end"))):
                continue
            a, b = kk["start"], kk["end"]
            if b - a > 8:
                a, b = a + 3, b - 3
            got = chroma_key(mono, a, b)
            if got is None:
                fail("keys[%d]" % i, "no harmonic sound to estimate from", kk["start"])
            elif got != (kk.get("tonic"), kk.get("mode")):
                fail("keys[%d]" % i, "truth %s %s but the chroma estimate of the harmonic stems says %s %s"
                     % (kk.get("tonic"), kk.get("mode"), got[0], got[1]), kk["start"])
    # ---- events against the audio
    spans_t = T.get("activity") or {}
    for i, e in enumerate(T.get("events", []) or []):
        if not (is_num(e.get("start")) and is_num(e.get("end"))):
            continue
        f = "events[%d]" % i
        if e.get("type") in ("entrance", "exit"):
            for sname in e.get("stems", []):
                edges = [s[0] if e["type"] == "entrance" else s[1] for s in spans_t.get(sname, [])]
                if not any(abs(e["start"] - x) <= 0.6 for x in edges):
                    fail(f, "%s of %r matches no activity span edge" % (e["type"], sname), e["start"])
        if e.get("type") == "silence":
            a, b = int((e["start"] + 0.05) * RATE), int((e["end"] - 0.05) * RATE)
            if b > a and float(np.sqrt(np.mean(mix[a:b].astype(np.float64) ** 2))) > SILENCE_LEVEL:
                fail(f, "the mix is not silent over the silence event", e["start"])
    # ---- relations
    check_relations(T, fail, dur)
    return fail.items


def seg_for(tempo, t):
    for s in tempo:
        if s["start"] - 1e-6 <= t <= s["end"] + 1e-6:
            return s
    return None


def check_tempo(T, fail, dur):
    tempo, beats, downs, meter = T.get("tempo") or [], T.get("beats") or [], T.get("downbeats") or [], T.get("meter") or []
    if not tempo:
        if beats or downs:
            fail("tempo", "tempo is empty (no tempo) but beats/downbeats are listed")
        return
    if not beats:
        fail("beats", "tempo is given but beats is empty")
        return
    if any(b < a for a, b in zip(beats, beats[1:])) or beats[0] < 0 or beats[-1] > dur + 1e-3:
        fail("beats", "not ordered or not in range")
        return
    for a, b in zip(tempo, tempo[1:]):
        if b["start"] < a["end"] - 1e-3:
            fail("tempo", "segments overlap", b["start"])
    bad = 0
    for a, b in zip(beats, beats[1:]):
        mid = 0.5 * (a + b)
        seg = seg_for(tempo, mid)
        if seg is None:
            bad += 1
            if bad <= 5:
                fail("tempo", "a beat interval lies in no tempo segment", mid)
            continue
        frac = (mid - seg["start"]) / (seg["end"] - seg["start"])
        bpm = seg["bpm"] + (seg["bpmEnd"] - seg["bpm"]) * frac
        want = 60.0 / bpm
        if abs((b - a) - want) > 0.02 * want + 3e-5:
            bad += 1
            if bad <= 5:
                fail("tempo", "beats are %.4f s apart but the tempo says %.2f bpm (%.4f s)" % (b - a, bpm, want), a)
    if bad > 5:
        fail("tempo", "... and %d more beat intervals that disagree" % (bad - 5))
    if downs:
        barr = np.array(beats)
        idx = []
        for d in downs:
            j = int(np.argmin(np.abs(barr - d)))
            if abs(barr[j] - d) > 0.001:
                fail("downbeats", "downbeat is not on a beat", d)
                return
            idx.append(j)
        for (d0, i0), (d1, i1) in zip(zip(downs, idx), zip(downs[1:], idx[1:])):
            per = None
            for m in meter:
                if m["start"] <= d0 + 1e-6:
                    per = m["beatsPerBar"]
            if per is not None and i1 - i0 != per:
                fail("downbeats", "%d beats between downbeats but the meter says %d" % (i1 - i0, per), d0)
                break
    elif meter:
        fail("downbeats", "meter given but no downbeats")


def check_relations(T, fail, dur):
    on = T.get("onsets") or {}
    act = T.get("activity") or {}
    beats = T.get("beats") or []
    for i, r in enumerate(T.get("relations", []) or []):
        f = "relations[%d]" % i
        if r.get("type") not in REL_TYPES or r.get("a") not in T["audio"]["stems"] or r.get("b") not in T["audio"]["stems"]:
            continue
        a, b = r["a"], r["b"]
        s0, s1 = r.get("start", 0.0), r.get("end", dur)
        if not (is_num(s0) and is_num(s1)) or not 0 <= s0 < s1 <= dur + 1e-3:
            fail(f, "span not in range")
            continue
        if r["type"] == "together":
            lag = float(r.get("lagMs", 0.0)) / 1000.0
            if a not in on or b not in on:
                fail(f, "together needs onsets for both stems", s0)
                continue
            ta = [t for t in on[a] if s0 <= t < s1]
            tb = np.array(on[b])
            if len(ta) < 8:
                fail(f, "fewer than 8 onsets of %r in the span" % a, s0)
                continue
            hit = sum(1 for t in ta if len(tb) and np.min(np.abs(tb - (t + lag))) <= 0.003)
            if hit / len(ta) < 0.6:
                fail(f, "only %d of %d onsets of %r are followed by one of %r after %.1f ms"
                     % (hit, len(ta), a, b, lag * 1000), s0)
        elif r["type"] == "alternating":
            sa = [s for s in act.get(a, []) if s[0] >= s0 - 1e-6 and s[1] <= s1 + 1e-6]
            sb = [s for s in act.get(b, []) if s[0] >= s0 - 1e-6 and s[1] <= s1 + 1e-6]
            if not sa or not sb:
                fail(f, "no activity spans of both stems inside the relation", s0)
                continue
            for x in sa:
                for y in sb:
                    if x[0] < y[1] and y[0] < x[1]:
                        fail(f, "%r and %r are active together at %.3f, not alternating" % (a, b, max(x[0], y[0])), x[0])
            lag = float(r.get("lagMs", 0.0)) / 1000.0
            for x in sa[:-1]:
                if not any(abs(y[0] - (x[0] + lag)) <= 0.3 for y in sb):
                    fail(f, "no phrase of %r starts %.0f ms after the phrase of %r" % (b, lag * 1000, a), x[0])
        elif r["type"] == "same grid":
            if len(beats) < 4 or a not in on or b not in on:
                fail(f, "same grid needs beats and onsets for both stems", s0)
                continue
            spb = float(np.median(np.diff(beats)))
            origin = beats[0]
            allon = np.array([t for t in on[a] + on[b] if s0 <= t < s1])
            ok = False
            for d in (1, 2, 3, 4, 6, 8, 12):
                step = spb / d
                off = np.abs(((allon - origin) / step) - np.round((allon - origin) / step)) * step
                if len(allon) and off.max() <= 0.003:
                    ok = True
                    break
            if not ok:
                fail(f, "the onsets of %r and %r do not all sit on one beat subdivision" % (a, b), s0)


def check_index(root, fails_by_song):
    p = Path(root) / "index.json"
    if not p.exists():
        return []
    out = []
    try:
        idx = json.loads(p.read_text())
    except Exception as ex:  # noqa: BLE001
        return ["FAIL index.json: unreadable: %s" % ex]
    for s in idx.get("songs", []):
        for name, h in s.get("files", {}).items():
            fp = Path(root) / s["id"] / name
            if not fp.exists() or hashlib.sha256(fp.read_bytes()).hexdigest() != h:
                out.append("FAIL %s index.json: sha256 of %s does not match the file" % (s["id"], name))
    return out


def main(argv):
    if len(argv) != 2:
        print("usage: check_songs.py DIR", file=sys.stderr)
        return 2
    root = Path(argv[1])
    songs = sorted(p for p in root.iterdir() if (p / "truth.json").exists()) if root.is_dir() else []
    if not songs:
        print("FAIL %s: no <id>/truth.json found" % root)
        return 1
    bad = 0
    for s in songs:
        items = check_song(s)
        if items:
            bad += 1
            print("\n".join(items))
        else:
            print("OK   %s" % s.name)
    extra = check_index(root, None)
    if extra:
        bad += 1
        print("\n".join(extra))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
