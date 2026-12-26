#!/usr/bin/env python3
"""The music lab's scorer: compares one method's estimate with a song's truth (formats: ../FORMAT.md).

    score.py --songs DIR... --estimates DIR --method NAME [--compare OTHER] --out REPORT.json --md REPORT.md
             [--include GLOB]... [--exclude GLOB]... [--open-holdout]

The scorer knows nothing about where either side came from. Rules it keeps:

* A truth field that is missing is not scored. An empty list is a claim of none and is scored.
* An estimate field that is missing is "not given" (with the method's reason, or "no reason given"): never zero,
  never dropped silently. An empty list is a claim of none.
* Beats are NOT trimmed. mir_eval's default drops beats before 5 s; published datasets annotate beats there. The
  5 s-trimmed F (`beatF5`) is also reported so the number can be set beside papers. Section boundaries are scored the
  usual way (the song's first and last boundary are dropped, mir_eval `trim=True`).
* Results are split by song set, `use` (tune / score / holdout) and the provenance of the truth field. Nothing is
  averaged over everything. Medians, and the worst three songs with a one-line reason.
* Holdout songs are refused unless --open-holdout is given.
* One song's failure (or one family's) is recorded and does not stop the others.
"""
import argparse
import fnmatch
import json
import math
import os
import re
import statistics
import sys
import warnings

import numpy as np

import mir_eval

TEMPO_TOLERANCE = 0.04
BEAT_WINDOW = 0.070
ONSET_WINDOW = 0.050
BOUNDARY_WINDOWS = (("boundaryF05", 0.5), ("boundaryF3", 3.0))
FRAME = 0.020                     # activity frames
BANDS = (("low", 0.0, 0.5), ("mid", 0.5, 0.8), ("high", 0.8, 1.0001))   # "high" is ADR-3211's
RIGHT_BEAT_F = 0.8                # a song-level beat / downbeat claim counts as right at or above this F

FIELD_ALIASES = {"key": "keys", "keys": "keys", "chord": "chords", "event": "events", "relation": "relations"}
FAMILY_FIELD = {  # measure -> truth field it comes from (for provenance)
    "beatF": "beats", "beatF5": "beats", "cmlt": "beats", "amlt": "beats", "downbeatF": "downbeats",
    "boundaryF05": "sections", "boundaryF3": "sections", "groupingF": "sections",
    "keyExact": "keys", "keyWeighted": "keys", "chordRoot": "chords", "chordMajmin": "chords",
    "eventPrecision": "events", "eventRecall": "events", "activityOverlap": "activity", "activityF1": "activity",
    "onsetF": "onsets", "relationRecall": "relations", "relationDecoyClear": "relations", "meterRight": "meter",
    "structEventPrecision": "events", "allEventPrecision": "events", "allEventRecall": "events", "structEventRecall": "events", "edgePrecision": "activity",
    "edgeRecall": "activity", "edgeF1": "activity", "sectionKeyWeighted": "keys", "steadyBeatRight": "tempo",
}
STRUCT_EVENT_TYPES = ("build", "drop", "break", "silence")   # the events that are not a stem's own edge
EDGE_TOLERANCE = 1.0              # an entrance or exit within this many seconds is the same one
EDGE_GRACE = 0.25                 # an entrance this near the start or an exit this near the end is not one
HEADLINE = ("beatF", "downbeatF", "boundaryF05", "boundaryF3", "groupingF", "onsetF", "keyWeighted", "eventRecall",
            "activityF1", "relationRecall", "structEventRecall", "edgeF1", "steadyBeatRight")


class HoldoutRefused(Exception):
    pass


# --- small helpers ---------------------------------------------------------------------------------------------

def _arr(x):
    return np.asarray(sorted(float(v) for v in x), dtype=float)


def _has(d, k):
    return k in d and d[k] is not None


def _norm_key(k):
    return "%s %s" % (k["tonic"], k["mode"])


def set_of(truth):
    i = truth.get("id", "")
    if truth.get("origin") == "generated":
        return "generated"
    m = re.match(r"^(aam|cand|gs|jazz|msx)-", i)
    if m:
        return m.group(1)
    if re.match(r"^r\d", i):
        return "core-real"
    return i.split("-")[0] or "other"


def _quiet(fn, *a, **k):
    with warnings.catch_warnings():
        warnings.simplefilter("ignore")
        return fn(*a, **k)


# --- families --------------------------------------------------------------------------------------------------

def f_events(ref, est, window):
    """F, precision, recall of one-to-one matching within `window`; both empty is perfect, one empty is zero."""
    if len(ref) == 0 and len(est) == 0:
        return 1.0, 1.0, 1.0
    if len(ref) == 0 or len(est) == 0:
        return 0.0, 0.0, 0.0
    m = mir_eval.util.match_events(ref, est, window)
    hits = len(m)
    p, r = hits / len(est), hits / len(ref)
    return (2 * p * r / (p + r) if p + r else 0.0), p, r


def beat_measures(ref, est):
    ref, est = _arr(ref), _arr(est)
    out = {}
    out["beatF"] = f_events(ref, est, BEAT_WINDOW)[0]
    if len(ref) == 0 or len(est) == 0:
        out["cmlt"] = out["amlt"] = 1.0 if len(ref) == len(est) else 0.0
    else:
        _, cmlt, _, amlt = _quiet(mir_eval.beat.continuity, ref, est)
        out["cmlt"], out["amlt"] = float(cmlt), float(amlt)
    r5, e5 = ref[ref >= 5.0], est[est >= 5.0]
    out["beatF5"] = f_events(r5, e5, BEAT_WINDOW)[0]
    return out


def dominant_tempo(segs):
    if not segs:
        return None
    best = max(segs, key=lambda s: float(s.get("end", 0)) - float(s.get("start", 0)))
    b0, b1 = float(best["bpm"]), float(best.get("bpmEnd", best["bpm"]))
    return (b0 + b1) / 2.0


def tempo_class(truth_segs, est_segs):
    if not truth_segs:
        return {"class": "right" if not est_segs else "claimed", "truthBpm": None, "estBpm": dominant_tempo(est_segs)}
    t = dominant_tempo(truth_segs)
    if not est_segs:
        return {"class": "missed", "truthBpm": t, "estBpm": None}
    e = dominant_tempo(est_segs)
    near = lambda a, b: abs(a - b) <= TEMPO_TOLERANCE * b  # noqa: E731
    cls = "right" if near(e, t) else "half" if near(e, t / 2) else "double" if near(e, t * 2) else "wrong"
    return {"class": cls, "truthBpm": t, "estBpm": e}


def _fill(secs, t0=None, t1=None):
    """Gapless intervals and labels (group names) from sections; a gap gets a label of its own."""
    secs = sorted(secs, key=lambda s: s["start"])
    iv, lb, pos, n = [], [], None, 0
    for s in secs:
        a, b = float(s["start"]), float(s["end"])
        if pos is not None and a > pos + 1e-9:
            iv.append([pos, a])
            lb.append("__gap%d" % n)
            n += 1
        iv.append([a, b])
        lb.append(str(s.get("group", s.get("label", ""))))
        pos = b
    return np.asarray(iv, dtype=float).reshape(-1, 2), lb


def _boundaries(secs):
    b = set()
    for s in secs:
        b.add(float(s["start"]))
        b.add(float(s["end"]))
    return sorted(b)


def section_measures(truth_secs, est_secs):
    out = {}
    rb, eb = _boundaries(truth_secs)[1:-1], _boundaries(est_secs)[1:-1]     # trim: first and last boundary
    for name, w in BOUNDARY_WINDOWS:
        if not rb and not eb:
            out[name] = 1.0
        elif not rb or not eb:
            out[name] = 0.0
        else:
            out[name] = float(f_events(np.asarray(rb), np.asarray(eb), w)[0])
    if not truth_secs and not est_secs:
        out["groupingF"] = 1.0
    elif not truth_secs or not est_secs:
        out["groupingF"] = 0.0
    else:
        ri, rl = _fill(truth_secs)
        ei, el = _fill(est_secs)
        t0, t1 = ri.min(), ri.max()
        ei, el = mir_eval.util.adjust_intervals(ei, el, t0, t1, "__pad", "__pad")
        ri, ei = ri - t0, ei - t0                       # mir_eval wants both to start at 0: the truth's span, moved
        _, _, f = _quiet(mir_eval.segment.pairwise, ri, rl, ei, el)
        out["groupingF"] = float(f)
    return out


def dominant_key(keys):
    if not keys:
        return None
    best = max(keys, key=lambda k: float(k["end"]) - float(k["start"]))
    return _norm_key(best)


def key_measures(truth_keys, est_keys):
    if not truth_keys:
        return {}
    r = dominant_key(truth_keys)
    e = dominant_key(est_keys)
    if e is None:
        return {"keyExact": 0.0, "keyWeighted": 0.0}
    return {"keyExact": 1.0 if r == e else 0.0, "keyWeighted": float(_quiet(mir_eval.key.weighted_score, r, e))}


def chord_measures(truth_ch, est_ch):
    ri = np.asarray([[c["start"], c["end"]] for c in truth_ch], dtype=float).reshape(-1, 2)
    rl = [c["label"] for c in truth_ch]
    if not truth_ch:
        return {}
    if not est_ch:
        return {"chordRoot": 0.0, "chordMajmin": 0.0}
    ei = np.asarray([[c["start"], c["end"]] for c in est_ch], dtype=float).reshape(-1, 2)
    el = [c["label"] for c in est_ch]
    ei, el = mir_eval.util.adjust_intervals(ei, el, ri.min(), ri.max(), mir_eval.chord.NO_CHORD, mir_eval.chord.NO_CHORD)
    iv, rl2, el2 = mir_eval.util.merge_labeled_intervals(ri, rl, ei, el)
    dur = mir_eval.util.intervals_to_durations(iv)
    return {"chordRoot": float(mir_eval.chord.weighted_accuracy(mir_eval.chord.root(rl2, el2), dur)),
            "chordMajmin": float(mir_eval.chord.weighted_accuracy(mir_eval.chord.majmin(rl2, el2), dur))}


def bar_seconds(truth):
    d = truth.get("downbeats") or []
    if len(d) >= 2:
        return float(statistics.median(np.diff(d)))
    bpm = dominant_tempo(truth.get("tempo") or [])
    if bpm:
        bpb = (truth.get("meter") or [{}])[0].get("beatsPerBar", 4)
        return 60.0 / bpm * bpb
    return 4.0


def event_measures(truth, est_events):
    tev, bar = truth["events"], bar_seconds(truth)
    used = set()
    hits = neutral = 0
    for e in est_events:
        best, bd = None, None
        for i, t in enumerate(tev):
            if i in used or t["type"] != e["type"]:
                continue
            d = abs(float(t["start"]) - float(e["start"]))
            if d <= bar and (bd is None or d < bd):
                best, bd = i, d
        if best is not None:
            used.add(best)
            if tev[best].get("ambiguous"):
                neutral += 1
            else:
                hits += 1
    est_counted = len(est_events) - neutral
    truth_counted = sum(1 for t in tev if not t.get("ambiguous"))
    out, info = {}, {"hits": hits, "falseAlarms": est_counted - hits, "ambiguousIgnored": neutral,
                     "truthCounted": truth_counted, "barSeconds": bar}
    if est_counted > 0:
        out["eventPrecision"] = hits / est_counted
    elif truth_counted == 0:
        out["eventPrecision"] = 1.0
    if truth_counted > 0:
        out["eventRecall"] = hits / truth_counted
    elif est_counted == 0:
        out["eventRecall"] = 1.0
    return out, info


def struct_event_measures(truth, est_events):
    """Builds, drops, breaks and silences only: the events that are not one stem starting or stopping, which a
    generated song lists only for the stems it chose to list (see `edge_measures` for those)."""
    sub = dict(truth, events=[t for t in truth["events"] if t["type"] in STRUCT_EVENT_TYPES])
    out, info = event_measures(sub, [e for e in est_events if e["type"] in STRUCT_EVENT_TYPES])
    return ({"structEventPrecision": out["eventPrecision"]} if "eventPrecision" in out else {}) | \
           ({"structEventRecall": out["eventRecall"]} if "eventRecall" in out else {}), info


def _truth_edges(truth):
    """Each stem's entrances and exits, from its activity spans: (type, stem, time). The song's own start and end
    are not edges."""
    dur = float(truth.get("durationSeconds", 0)) or max([e for v in truth["activity"].values() for _, e in v] or [0.0])
    edges = []
    for stem, spans in truth["activity"].items():
        for s, e in spans:
            if float(s) > EDGE_GRACE:
                edges.append(("entrance", stem, float(s)))
            if float(e) < dur - EDGE_GRACE:
                edges.append(("exit", stem, float(e)))
    return edges


def edge_measures(truth, est_events):
    """Entrances and exits against the edges of the truth's activity spans, stem by stem, within one second."""
    tedges = _truth_edges(truth)
    eedges = [(e["type"], st, float(e["start"])) for e in est_events if e["type"] in ("entrance", "exit")
              for st in (e.get("stems") or [])]
    # When every stem goes quiet together the engine reports one silence, with the stems that stopped and restarted
    # in it: those are the stems' exit at its start and entrance at its end.
    for e in est_events:
        if e["type"] == "silence":
            for st in (e.get("stems") or []):
                eedges.append(("exit", st, float(e["start"])))
                eedges.append(("entrance", st, float(e["end"])))
    used, hits = set(), 0
    for typ, stem, t in eedges:
        best, bd = None, None
        for i, (ty, st, tt) in enumerate(tedges):
            if i in used or ty != typ or st != stem:
                continue
            d = abs(tt - t)
            if d <= EDGE_TOLERANCE and (bd is None or d < bd):
                best, bd = i, d
        if best is not None:
            used.add(best)
            hits += 1
    out = {}
    p = hits / len(eedges) if eedges else (1.0 if not tedges else 0.0)
    r = hits / len(tedges) if tedges else (1.0 if not eedges else 0.0)
    out["edgePrecision"], out["edgeRecall"] = p, r
    out["edgeF1"] = 2 * p * r / (p + r) if p + r else 0.0
    return out, {"edgeHits": hits, "edgeEstimated": len(eedges), "edgeTruth": len(tedges)}


def section_key_measures(truth_keys, est_section_keys):
    """Each estimated section key against the truth key in force at the middle of that section."""
    scores = []
    for sk in est_section_keys:
        mid = (float(sk["start"]) + float(sk["end"])) / 2
        cover = [k for k in truth_keys if float(k["start"]) <= mid < float(k["end"])]
        if not cover or not sk.get("tonic"):
            if cover:
                scores.append(0.0)       # a truth key was there and none was found
            continue
        scores.append(float(_quiet(mir_eval.key.weighted_score, _norm_key(cover[0]), _norm_key(sk))))
    return {"sectionKeyWeighted": sum(scores) / len(scores)} if scores else {}


def _raster(spans, n):
    a = np.zeros(n, dtype=bool)
    for s, e in spans:
        a[max(0, int(round(s / FRAME))):max(0, min(n, int(round(e / FRAME))))] = True
    return a


def _union_len(spans):
    tot, cur_s, cur_e = 0.0, None, None
    for s, e in sorted((float(a), float(b)) for a, b in spans):
        if cur_e is None or s > cur_e:
            if cur_e is not None:
                tot += cur_e - cur_s
            cur_s, cur_e = s, e
        else:
            cur_e = max(cur_e, e)
    return tot + (cur_e - cur_s if cur_e is not None else 0.0)


def activity_measures(truth, est_act):
    dur = float(truth.get("durationSeconds", 0)) or max([e for v in truth["activity"].values() for _, e in v] or [1.0])
    n = int(math.ceil(dur / FRAME)) + 1
    ov, f1s, absent = [], [], []
    for key, tspans in truth["activity"].items():
        if key not in est_act:
            absent.append(key)
            continue
        espans = est_act[key]
        ra, ea = _raster(tspans, n), _raster(espans, n)
        inter, union = int((ra & ea).sum()), int((ra | ea).sum())
        ov.append(1.0 if union == 0 else inter / union)
        tp = inter
        p = tp / ea.sum() if ea.sum() else (1.0 if not ra.sum() else 0.0)
        r = tp / ra.sum() if ra.sum() else (1.0 if not ea.sum() else 0.0)
        f1s.append(2 * p * r / (p + r) if p + r else 0.0)
    out = {}
    if ov:
        out["activityOverlap"], out["activityF1"] = float(np.mean(ov)), float(np.mean(f1s))
    return out, {"stemsScored": len(ov), "stemsAbsent": absent}


def onset_measures(truth_on, est_on):
    fs, scored = [], []
    for key, ref in truth_on.items():
        if key in est_on:
            fs.append(f_events(_arr(ref), _arr(est_on[key]), ONSET_WINDOW)[0])
            scored.append(key)
    if "mix" in est_on and "mix" not in truth_on:           # the mix's onsets against every stem's together
        allr = sorted(t for v in truth_on.values() for t in v)
        fs.append(f_events(_arr(allr), _arr(est_on["mix"]), ONSET_WINDOW)[0])
        scored.append("mix(all stems)")
    if not fs:
        return {}, {"scored": []}
    return {"onsetF": float(np.mean(fs))}, {"scored": scored}


def relation_measures(truth_rel, est_rel):
    def pair(r):
        return frozenset((r["a"], r["b"]))
    epairs = {}
    for r in est_rel:
        if r.get("type") != "unrelated":
            epairs.setdefault(pair(r), []).append(r)
    want = [r for r in truth_rel if r["type"] != "unrelated"]
    decoys = [r for r in truth_rel if r["type"] == "unrelated"]
    out, lags, found = {}, [], 0
    for r in want:
        for c in epairs.get(pair(r), []):
            if c.get("type") == r["type"]:
                found += 1
                lags.append(abs(float(c.get("lagMs", 0)) - float(r.get("lagMs", 0))))
                break
    if want:
        out["relationRecall"] = found / len(want)
    alarms = sum(1 for r in decoys if pair(r) in epairs)
    if decoys:
        out["relationDecoyClear"] = 1.0 - alarms / len(decoys)
    return out, {"found": found, "wanted": len(want), "lagErrorMs": lags, "decoyFalseAlarms": alarms,
                 "otherPairsReported": sum(1 for p in epairs if p not in {pair(r) for r in truth_rel})}


def band(c):
    for name, lo, hi in BANDS:
        if lo <= c < hi:
            return name
    return "high"


def confidence_items(truth, est, m, tempo):
    items = []   # (kind, confidence, right)
    if _has(est, "beatsConfidence") and "beatF" in m:
        items.append(("beats", float(est["beatsConfidence"]), m["beatF"] >= RIGHT_BEAT_F))
    dc = est.get("downbeatsConfidence", est.get("downbeatConfidence"))
    if dc is not None and "downbeatF" in m:
        items.append(("downbeats", float(dc), m["downbeatF"] >= RIGHT_BEAT_F))
    if tempo and _has(est, "tempo") and est["tempo"]:
        for seg in est["tempo"]:
            if "confidence" in seg:
                mid = (float(seg["start"]) + float(seg["end"])) / 2
                cover = [t for t in truth.get("tempo") or [] if float(t["start"]) <= mid <= float(t["end"])]
                if not truth.get("tempo"):
                    ok = False                                   # the song has no tempo: any claim is wrong
                else:
                    ref = dominant_tempo(cover or truth["tempo"])
                    ok = abs(float(seg["bpm"]) - ref) <= TEMPO_TOLERANCE * ref
                items.append(("tempo", float(seg["confidence"]), ok))
    if _has(truth, "sections") and _has(est, "sections"):
        tb = np.asarray(_boundaries(truth["sections"]))
        for i, s in enumerate(est["sections"]):
            if i > 0 and "confidence" in s and len(tb):
                items.append(("sections", float(s["confidence"]), bool(np.min(np.abs(tb - float(s["start"]))) <= 0.5)))
    if _has(truth, "events") and _has(est, "events"):
        bar = bar_seconds(truth)
        tedges = _truth_edges(truth) if est.get("stemsHeard") and _has(truth, "activity") and truth["activity"] else []
        for e in est["events"]:
            if "confidence" not in e:
                continue
            if e["type"] in ("entrance", "exit"):
                # one stem's edge: right when that stem has that edge within a second, by its activity spans
                if tedges:
                    ok = any(ty == e["type"] and st in (e.get("stems") or []) and abs(tt - float(e["start"])) <= EDGE_TOLERANCE
                             for ty, st, tt in tedges)
                    items.append(("events", float(e["confidence"]), ok))
                continue
            ok = any(t["type"] == e["type"] and abs(float(t["start"]) - float(e["start"])) <= bar
                     and not t.get("ambiguous") for t in truth["events"])
            items.append(("events", float(e["confidence"]), ok))
    if "steadyBeatRight" in m and est.get("steadyBeat", {}).get("confidence") is not None:
        items.append(("steadyBeat", float(est["steadyBeat"]["confidence"]), m["steadyBeatRight"] >= 1.0))
    if "keyExact" in m and est.get("keys") and est["keys"][0].get("confidence") is not None:
        items.append(("keys", float(est["keys"][0]["confidence"]), m["keyExact"] >= 1.0))
    agg = {}
    for kind, c, ok in items:
        a = agg.setdefault((kind, band(c)), {"kind": kind, "band": band(c), "n": 0, "right": 0})
        a["n"] += 1
        a["right"] += 1 if ok else 0
    return list(agg.values())


# --- reasons for the worst songs (checked against the data, not guessed) ---------------------------------------

def explain_beats(ref, est):
    ref, est = _arr(ref), _arr(est)
    if len(ref) == 0:
        return "the song has no beats and the method gave %d" % len(est)
    if len(est) == 0:
        return "no beats given"
    if len(est) < 2 or len(ref) < 2:
        return "too few beats (%d vs %d)" % (len(est), len(ref))
    ratio = float(np.median(np.diff(est)) / np.median(np.diff(ref)))
    for r, text in ((2.0, "half tempo: estimate spacing is twice the truth's"),
                    (0.5, "double tempo: estimate spacing is half the truth's"),
                    (1.5, "estimate spacing is 1.5x the truth's (3:2 against the truth)"),
                    (2 / 3, "estimate spacing is 2/3 of the truth's (3:2 against the truth)")):
        if abs(ratio - r) <= 0.06 * r:
            return text
    ti = float(np.median(np.diff(ref)))
    d = np.array([est[i] - ref[np.argmin(np.abs(ref - est[i]))] for i in range(len(est))])
    off = float(np.median(d))
    shifted = f_events(ref, est - off, BEAT_WINDOW)[0]
    if shifted >= 0.5 and abs(off) > BEAT_WINDOW:
        if abs(abs(off) - ti / 2) <= 0.1 * ti:
            return "off-beat: the grid sits half a beat from the truth's (offset %+.0f ms)" % (off * 1000)
        return "constant offset of %+.0f ms; the spacing is right" % (off * 1000)
    end = max(ref[-1], est[-1])
    q = []
    for k in range(4):
        lo, hi = end * k / 4, end * (k + 1) / 4
        rq, eq = ref[(ref >= lo) & (ref < hi)], est[(est >= lo) & (est < hi)]
        q.append("%.2f" % f_events(rq, eq, BEAT_WINDOW)[0])
    return "grid does not follow the truth's beats (%d vs %d beats, spacing ratio %.2f; F by quarter of the song %s)" % (
        len(est), len(ref), ratio, "/".join(q))


def explain_downbeats(truth, est):
    rb, eb = _arr(truth.get("beats", [])), _arr(est.get("beats", []))
    rd, ed = _arr(truth["downbeats"]), _arr(est.get("downbeats", []))
    if len(ed) == 0:
        return "no downbeats given"
    tm = (truth.get("meter") or [{}])[0].get("beatsPerBar")
    em = ((est.get("meter") or [{}])[0] or {}).get("beatsPerBar")
    if tm and em and tm != em and len(rb) and len(eb) and f_events(rb, eb, BEAT_WINDOW)[0] >= 0.5:
        return "beats right, but the song has %d beats a bar and the method gives %d%s" % (
            tm, em, " (assumed)" if est.get("meterAssumed") else "")
    if len(rb) and len(eb) and f_events(rb, eb, BEAT_WINDOW)[0] >= 0.5 and len(rd) and len(rb) > 1:
        ti = float(np.median(np.diff(rb)))
        for k in range(1, 4):
            if f_events(rd, ed + k * ti, BEAT_WINDOW)[0] >= 0.5 or f_events(rd, ed - k * ti, BEAT_WINDOW)[0] >= 0.5:
                return "beats right but bar lines on the wrong beat (off by %d beat%s)" % (k, "s" if k > 1 else "")
        return "beats right but bar lines do not land on the truth's downbeats"
    return "beats wrong first (%s)" % explain_beats(rb, eb)


def explain_sections(truth, est, name):
    tb, eb = _boundaries(truth["sections"])[1:-1], _boundaries(est.get("sections", []))[1:-1]
    base = "%d inner boundaries given vs %d true" % (len(eb), len(tb))
    if tb and eb:
        t = np.asarray(tb)
        d = np.array([e - t[np.argmin(np.abs(t - e))] for e in eb])
        med, spread = float(np.median(d)), float(np.percentile(np.abs(d - np.median(d)), 75))
        if abs(med) > 0.5 and spread <= 0.25 * abs(med) + 0.1 and len(eb) >= 3:
            bar = bar_seconds(truth)
            base += "; each is typically %.1f s %s the truth's (%.2f bars)" % (
                abs(med), "late" if med > 0 else "early", abs(med) / bar)
    if name == "groupingF":
        tg, eg = len({s.get("group") for s in truth["sections"]}), len({s.get("group") for s in est.get("sections", [])})
        return "%s; %d groups given vs %d true" % (base, eg, tg)
    return base


def explain_generic(truth, est, name):
    if name == "onsetF":
        on, tr = est.get("onsets", {}), truth["onsets"]
        parts = []
        if "mix" in on and "mix" not in tr:
            parts.append("mix: %d given vs %d true across all stems" % (len(on["mix"]), sum(len(v) for v in tr.values())))
        for k in list(tr)[:3]:
            if k in on:
                parts.append("%s: %d given vs %d true" % (k, len(on[k]), len(tr[k])))
        return "onsets within 50 ms: " + "; ".join(parts)
    return "low score"


# --- one song --------------------------------------------------------------------------------------------------

def score_song(truth, est, option=None):
    """Scores one song. `est` is None when the method wrote no file for it."""
    res = {"id": truth.get("id"), "use": truth.get("use"), "set": set_of(truth), "origin": truth.get("origin"),
           "provenance": dict(truth.get("provenance") or {}), "measures": {}, "notGiven": {}, "reasons": {},
           "errors": [], "trimming": {"beats": "none", "boundaries": "first and last boundary of the song dropped"},
           "notes": []}
    unavailable = {}
    if est is not None:
        for u in est.get("unavailable") or []:
            unavailable[FIELD_ALIASES.get(u.get("what"), u.get("what"))] = u.get("reason", "no reason given")
        res["input"] = est.get("input")
        res["method"] = est.get("method")
        res["methodVersion"] = est.get("methodVersion")
        if est.get("cost"):
            res["cost"] = est["cost"]
        for n in est.get("notes") or []:
            res["notes"].append(n)

    m = res["measures"]

    def given(field):
        """True when the estimate has the field; else records why not."""
        if est is None:
            res["notGiven"][field] = "no estimate file for this song"
            return False
        if _has(est, field):
            return True
        res["notGiven"][field] = unavailable.get(field) or "missing, no reason given"
        return False

    def family(name, fn):
        try:
            fn()
        except Exception as ex:  # one family's failure must not hide the others
            res["errors"].append({"what": name, "error": "%s: %s" % (type(ex).__name__, ex)})

    def beats():
        if not _has(truth, "beats") or not given("beats"):
            return
        if not isinstance(est["beats"], list):
            raise ValueError("beats is not a list")
        out = beat_measures(truth["beats"], est["beats"])
        m.update(out)
        if out["beatF"] < 1.0:
            res["reasons"]["beatF"] = explain_beats(truth["beats"], est["beats"])

    def downbeats():
        if not _has(truth, "downbeats") or not given("downbeats"):
            return
        if not isinstance(est["downbeats"], list):
            raise ValueError("downbeats is not a list")
        m["downbeatF"] = f_events(_arr(truth["downbeats"]), _arr(est["downbeats"]), BEAT_WINDOW)[0]
        if m["downbeatF"] < 1.0:
            res["reasons"]["downbeatF"] = explain_downbeats(truth, est)

    def tempo():
        if not _has(truth, "tempo") or not given("tempo"):
            return
        res["tempo"] = tempo_class(truth["tempo"], est["tempo"])

    def steady():
        # The song has a steady beat when its truth lists a tempo; an empty list is "known to have none".
        if est is None or not _has(truth, "tempo") or not isinstance(est.get("steadyBeat"), dict):
            return
        m["steadyBeatRight"] = 1.0 if bool(est["steadyBeat"].get("steady")) == bool(truth["tempo"]) else 0.0

    def meter():
        if not _has(truth, "meter") or not truth["meter"] or not given("meter"):
            return
        t0 = truth["meter"][0]["beatsPerBar"]
        e0 = est["meter"][0]["beatsPerBar"] if est["meter"] else None
        m["meterRight"] = 1.0 if t0 == e0 else 0.0
        if est.get("meterAssumed"):
            res["notes"].append("meter is assumed by the method, not estimated: meterRight is not evidence of detection")

    def sections():
        if not _has(truth, "sections") or not given("sections"):
            return
        out = section_measures(truth["sections"], est["sections"])
        m.update(out)
        for k in ("boundaryF05", "groupingF"):
            if out[k] < 1.0:
                res["reasons"][k] = explain_sections(truth, est, k)

    def keys():
        if not _has(truth, "keys") or not truth["keys"] or not given("keys"):
            return
        m.update(key_measures(truth["keys"], est["keys"]))
        if est.get("sectionKeys"):
            m.update(section_key_measures(truth["keys"], est["sectionKeys"]))

    def chords():
        if not _has(truth, "chords") or not truth["chords"] or not given("chords"):
            return
        try:
            m.update(chord_measures(truth["chords"], est["chords"]))
        except mir_eval.chord.InvalidChordException as ex:
            res["notes"].append("chords not scored: label not in Harte syntax (%s)" % ex)

    def events():
        if not _has(truth, "events") or not given("events"):
            return
        out, info = event_measures(truth, est["events"])
        m.update(out)
        res["events"] = info
        sout, sinfo = struct_event_measures(truth, est["events"])
        m.update(sout)
        res["structEvents"] = sinfo
        # Entrances and exits are scored stem by stem against the activity spans, when the method heard the stems.
        if est.get("stemsHeard") and _has(truth, "activity") and truth["activity"]:
            eout, einfo = edge_measures(truth, est["events"])
            m.update(eout)
            res["edges"] = einfo
            # One precision and recall over every event reported: the structural ones against the truth's events, the
            # entrances and exits against the activity edges.
            sh, sn = sinfo["hits"], sinfo["hits"] + sinfo["falseAlarms"]
            eh, en = einfo["edgeHits"], einfo["edgeEstimated"]
            est_n, truth_n = sn + en, sinfo["truthCounted"] + einfo["edgeTruth"]
            hits = sh + eh
            m["allEventPrecision"] = hits / est_n if est_n else (1.0 if not truth_n else 0.0)
            m["allEventRecall"] = hits / truth_n if truth_n else (1.0 if not est_n else 0.0)

    def activity():
        if not _has(truth, "activity") or not truth["activity"] or not given("activity"):
            return
        out, info = activity_measures(truth, est["activity"])
        m.update(out)
        res["activityInfo"] = info
        if info["stemsAbsent"]:
            res["notes"].append("activity: no estimate for stems %s" % ", ".join(info["stemsAbsent"]))

    def onsets():
        if not _has(truth, "onsets") or not truth["onsets"] or not given("onsets"):
            return
        out, info = onset_measures(truth["onsets"], est["onsets"])
        m.update(out)
        res["onsetInfo"] = info
        if out and out["onsetF"] < 1.0:
            res["reasons"]["onsetF"] = explain_generic(truth, est, "onsetF")

    def relations():
        if not _has(truth, "relations") or not given("relations"):
            return
        out, info = relation_measures(truth["relations"], est["relations"])
        m.update(out)
        res["relations"] = info

    for name, fn in (("beats", beats), ("downbeats", downbeats), ("tempo", tempo), ("steadyBeat", steady), ("meter", meter),
                     ("sections", sections), ("keys", keys), ("chords", chords), ("events", events),
                     ("activity", activity), ("onsets", onsets), ("relations", relations)):
        family(name, fn)
    res["confidence"] = []
    if est is not None:
        family("confidence", lambda: res.__setitem__("confidence", confidence_items(truth, est, m, res.get("tempo"))))
    res["measureProvenance"] = {k: res["provenance"].get(FAMILY_FIELD.get(k, ""), "unknown") for k in m}
    return res


# --- a run -----------------------------------------------------------------------------------------------------

def _load_json(p):
    with open(p) as f:
        return json.load(f)


def find_songs(dirs, include=(), exclude=()):
    out = []
    for d in dirs:
        d = os.fspath(d)
        if os.path.isfile(os.path.join(d, "truth.json")):
            cands = [d]
        else:
            cands = [os.path.join(d, n) for n in sorted(os.listdir(d)) if os.path.isfile(os.path.join(d, n, "truth.json"))]
        for c in cands:
            sid = os.path.basename(c.rstrip("/"))
            if include and not any(fnmatch.fnmatch(sid, g) for g in include):
                continue
            if exclude and any(fnmatch.fnmatch(sid, g) for g in exclude):
                continue
            out.append(c)
    return out


def load_estimate(estimates, method, sid):
    p = os.path.join(os.fspath(estimates), method, sid + ".json")
    return _load_json(p) if os.path.isfile(p) else None


def _median(v):
    return statistics.median(v) if v else None


CONF_FIELD = {"beats": "beats", "downbeats": "downbeats", "tempo": "tempo", "sections": "sections", "events": "events",
              "steadyBeat": "tempo", "keys": "keys"}
TEMPO_CLASSES = ("right", "half", "double", "wrong", "claimed", "missed")


def aggregate(songs):
    """Groups by (set, use, provenance of the truth field). Each item a song contributes (a measure, a tempo class, a
    not-given field, a confidence count) goes to the group of the provenance of the field it came from, so `read`
    answers are never mixed with the rest."""
    G = {}

    def grp(s, prov):
        key = (s["set"], s["use"], prov)
        g = G.get(key)
        if g is None:
            g = G[key] = {"vals": {}, "tempo": {}, "ng": {}, "conf": {}, "ids": set(), "cost": {}}
        g["ids"].add(s["id"])
        if s.get("cost"):
            g["cost"][s["id"]] = s["cost"]
        return g

    reasons = {}
    for s in songs:
        reasons[s["id"]] = s["reasons"]
        for name, val in s["measures"].items():
            grp(s, s["measureProvenance"].get(name, "unknown"))["vals"].setdefault(name, []).append((s["id"], val))
        if "tempo" in s:
            g = grp(s, s["provenance"].get("tempo", "unknown"))
            g["tempo"][s["tempo"]["class"]] = g["tempo"].get(s["tempo"]["class"], 0) + 1
        for f, why in s["notGiven"].items():
            d = grp(s, s["provenance"].get(f, "unknown"))["ng"].setdefault(f, {"n": 0, "reasons": []})
            d["n"] += 1
            if why not in d["reasons"]:
                d["reasons"].append(why)
        for c in s.get("confidence", []):
            g = grp(s, s["provenance"].get(CONF_FIELD.get(c["kind"], ""), "unknown"))
            a = g["conf"].setdefault((c["kind"], c["band"]), {"kind": c["kind"], "band": c["band"], "n": 0, "right": 0})
            a["n"] += c["n"]
            a["right"] += c["right"]
    groups = []
    for (st, use, prov) in sorted(G):
        g = G[(st, use, prov)]
        out = {"set": st, "use": use, "provenance": prov, "songs": len(g["ids"]), "measures": {}, "worst": {},
               "notGiven": g["ng"], "confidence": sorted(g["conf"].values(), key=lambda a: (a["kind"], a["band"]))}
        for name, vals in sorted(g["vals"].items()):
            xs = [v for _, v in vals]
            out["measures"][name] = {"n": len(xs), "median": _median(xs), "mean": sum(xs) / len(xs), "min": min(xs)}
            if name in HEADLINE:
                worst = sorted(vals, key=lambda iv: (iv[1], iv[0]))[:3]
                out["worst"][name] = [{"id": i, "value": v, "reason": reasons[i].get(name) or "score %.2f" % v}
                                      for i, v in worst]
        if g["tempo"]:
            out["tempo"] = dict({c: g["tempo"].get(c, 0) for c in TEMPO_CLASSES}, n=sum(g["tempo"].values()))
        secs = [c["seconds"] for c in g["cost"].values() if c.get("seconds") is not None]
        mem = [c["peakMemoryMb"] for c in g["cost"].values() if c.get("peakMemoryMb") is not None]
        if secs or mem:
            out["cost"] = {"n": len(g["cost"]), "secondsMedian": _median(secs), "peakMemoryMbMedian": _median(mem)}
        groups.append(out)
    return groups


def compare_runs(a_songs, b_songs, a_name, b_name):
    ain, bin_ = {s.get("input") for s in a_songs}, {s.get("input") for s in b_songs}
    out = {"a": a_name, "b": b_name, "inputsA": sorted(x or "?" for x in ain), "inputsB": sorted(x or "?" for x in bin_),
           "inputsDiffer": ain != bin_}
    if out["inputsDiffer"]:
        out["note"] = ("not comparable: %s heard %s and %s heard %s; a method that heard stems is never set beside "
                       "one that heard only the mix" % (a_name, out["inputsA"], b_name, out["inputsB"]))
        out["groups"] = []
        return out
    out["note"] = "difference = %s minus %s, on songs both scored; medians of the paired differences" % (a_name, b_name)
    bi = {s["id"]: s for s in b_songs}
    buckets = {}
    for s in a_songs:
        o = bi.get(s["id"])
        if not o:
            continue
        for k, v in s["measures"].items():
            if k in o["measures"]:
                key = (s["set"], s["use"], s["measureProvenance"].get(k, "unknown"))
                buckets.setdefault(key, {}).setdefault(k, []).append((v, o["measures"][k]))
    out["groups"] = [{"set": k[0], "use": k[1], "provenance": k[2],
                      "delta": {n: _median([x - y for x, y in p]) for n, p in v.items()},
                      "a": {n: _median([x for x, _ in p]) for n, p in v.items()},
                      "b": {n: _median([y for _, y in p]) for n, p in v.items()},
                      "n": {n: len(p) for n, p in v.items()}} for k, v in sorted(buckets.items())]
    return out


def run(songs_dirs, estimates, method, open_holdout=False, compare=None, include=(), exclude=()):
    rep = {"method": method, "songs": [], "refused": [], "errors": [], "groups": [],
           "trimming": {"beats": "none (mir_eval's 5 s trim is not applied; beatF5 reports the trimmed number)",
                        "boundaries": "the song's first and last boundary are dropped (trim=True)"},
           "openHoldout": bool(open_holdout)}
    for path in find_songs(songs_dirs, include, exclude):
        sid = os.path.basename(path.rstrip("/"))
        try:
            truth = _load_json(os.path.join(path, "truth.json"))
            sid = truth.get("id", sid)
            if truth.get("use") == "holdout" and not open_holdout:
                rep["refused"].append({"id": sid, "reason": "holdout song; --open-holdout was not given"})
                continue
            est = load_estimate(estimates, method, sid)
            rep["songs"].append(score_song(truth, est))
        except Exception as ex:
            rep["errors"].append({"id": sid, "error": "%s: %s" % (type(ex).__name__, ex)})
    for s in rep["songs"]:
        for e in s["errors"]:
            rep["errors"].append({"id": s["id"], "what": e["what"], "error": e["error"]})
    rep["groups"] = aggregate(rep["songs"])
    if compare:
        other = []
        for s in rep["songs"]:
            est = load_estimate(estimates, compare, s["id"])
            if est is None:
                continue
            truth = _load_json(os.path.join(next(p for p in find_songs(songs_dirs, [s["id"]])), "truth.json"))
            try:
                other.append(score_song(truth, est))
            except Exception as ex:
                rep["errors"].append({"id": s["id"], "what": "compare", "error": str(ex)})
        rep["compare"] = compare_runs(rep["songs"], other, method, compare)
    return rep


# --- the markdown ----------------------------------------------------------------------------------------------

def _f(x, nd=2):
    return "-" if x is None else ("%.*f" % (nd, x))


def to_markdown(rep):
    L = ["# Music lab report: %s" % rep["method"], ""]
    ins = sorted({s.get("input") or "?" for s in rep["songs"]})
    L += ["Input heard: %s. Songs scored: %d. Holdout opened: %s." % (", ".join(ins), len(rep["songs"]),
                                                                     "yes" if rep["openHoldout"] else "no"),
          "", "Trimming: beats %s. Boundaries: %s." % (rep["trimming"]["beats"], rep["trimming"]["boundaries"]),
          "Tempo columns: right / half / double / wrong / (claimed a tempo on a beatless song, or said none on a song with one). "
          "Each row is a song set, its `use`, and the provenance of the truth it was scored against (`read` answers "
          "are never mixed with the others). Medians; `n` is songs.", ""]
    cols = [("n", None), ("beat F", "beatF"), ("downbeat F", "downbeatF"), ("bnd F 0.5s", "boundaryF05"),
            ("bnd F 3s", "boundaryF3"), ("group F", "groupingF"), ("onset F", "onsetF")]
    L += ["| set | use | prov | " + " | ".join(c for c, _ in cols) + " | tempo right/half/double/wrong/none-wrong | s/song | MB |",
          "|" + "---|" * (len(cols) + 6)]
    for g in rep["groups"]:
        cells = [str(g["songs"])] + [_f(g["measures"].get(k, {}).get("median")) if k else None for _, k in cols[1:]]
        t = g.get("tempo")
        ts = "%d/%d/%d/%d/%d of %d" % (t["right"], t["half"], t["double"], t["wrong"], t["claimed"] + t["missed"], t["n"]) if t else "-"
        c = g.get("cost") or {}
        L.append("| %s | %s | %s | %s | %s | %s | %s |" % (g["set"], g["use"], g["provenance"], " | ".join(cells), ts,
                                                         _f(c.get("secondsMedian"), 1), _f(c.get("peakMemoryMbMedian"), 0)))
    L += ["", "## Other measures (medians)", ""]
    for g in rep["groups"]:
        rest = {k: v for k, v in g["measures"].items() if k not in [c for _, c in cols if c]}
        if rest:
            L.append("- %s / %s / %s: %s" % (g["set"], g["use"], g["provenance"],
                                            ", ".join("%s %s (n=%d)" % (k, _f(v["median"]), v["n"]) for k, v in rest.items())))
    L += ["", "## Not given", ""]
    any_ng = False
    for g in rep["groups"]:
        for f, d in sorted(g["notGiven"].items()):
            any_ng = True
            L.append("- %s / %s / %s: **%s** not given for %d song%s: %s" % (
                g["set"], g["use"], g["provenance"], f, d["n"], "s" if d["n"] != 1 else "", "; ".join(d["reasons"])))
    if not any_ng:
        L.append("(nothing)")
    L += ["", "## Worst three songs", ""]
    for g in rep["groups"]:
        for k, ws in g["worst"].items():
            if k not in ("beatF", "downbeatF", "boundaryF05", "groupingF", "onsetF"):
                continue
            L.append("- %s / %s / %s, %s: %s" % (g["set"], g["use"], g["provenance"], k,
                                                 "; ".join("%s %.2f (%s)" % (w["id"], w["value"], w["reason"]) for w in ws)))
    L += ["", "## Confidence: how often each band is right", "",
          "A beat or downbeat claim is right at F >= %.1f; a tempo claim when its class is right; a section when its "
          "start lies within 0.5 s of a true boundary; an event when it matches a true event within a bar." % RIGHT_BEAT_F, ""]
    any_c = False
    for g in rep["groups"]:
        for c in g["confidence"]:
            any_c = True
            L.append("- %s / %s / %s, %s, %s band: %d of %d right (%.0f%%)" % (
                g["set"], g["use"], g["provenance"], c["kind"], c["band"], c["right"], c["n"], 100.0 * c["right"] / c["n"]))
    if not any_c:
        L.append("(no confidences given)")
    if rep["refused"]:
        L += ["", "## Refused", ""] + ["- %s: %s" % (r["id"], r["reason"]) for r in rep["refused"]]
    if rep["errors"]:
        L += ["", "## Errors", ""] + ["- %s %s: %s" % (e["id"], e.get("what", ""), e["error"]) for e in rep["errors"]]
    if rep.get("compare"):
        c = rep["compare"]
        L += ["", "## Compared with %s" % c["b"], "", c["note"], ""]
        for g in c["groups"]:
            L.append("- %s / %s / %s: " % (g["set"], g["use"], g["provenance"]) + ", ".join(
                "%s %+.2f" % (k, v) for k, v in g["delta"].items() if v is not None and k in HEADLINE))
    return "\n".join(L) + "\n"


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--songs", nargs="+", required=True)
    ap.add_argument("--estimates", required=True)
    ap.add_argument("--method", required=True)
    ap.add_argument("--compare")
    ap.add_argument("--out", required=True)
    ap.add_argument("--md", required=True)
    ap.add_argument("--include", action="append", default=[], help="song id glob; repeatable")
    ap.add_argument("--exclude", action="append", default=[], help="song id glob; repeatable")
    ap.add_argument("--open-holdout", action="store_true", help="score holdout songs (end of the project only)")
    a = ap.parse_args(argv)
    rep = run(a.songs, a.estimates, a.method, open_holdout=a.open_holdout, compare=a.compare,
              include=a.include, exclude=a.exclude)
    with open(a.out, "w") as f:
        json.dump(rep, f, indent=1)
    with open(a.md, "w") as f:
        f.write(to_markdown(rep))
    if rep["refused"]:
        print("refused %d holdout song(s): %s" % (len(rep["refused"]), ", ".join(r["id"] for r in rep["refused"])),
              file=sys.stderr)
    print("scored %d songs, %d errors" % (len(rep["songs"]), len(rep["errors"])))
    return 0


if __name__ == "__main__":
    sys.exit(main())
