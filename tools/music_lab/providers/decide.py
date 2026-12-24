#!/usr/bin/env python3
"""The decision rule of docs/music-intelligence/04-targets.md: is method B clearly better than method A?

    decide.py --songs DIR... --estimates DIR --a engine --b <method> [--deciding] [--json OUT]
              [--include GLOB]... [--exclude GLOB]...

Method-neutral: it reads two folders of estimates (FORMAT.md) and the truth, and knows nothing about either method.
Measures come from score/score.py; nothing is re-implemented here.

The rule, per capability: clearly better when (1) the mean paired gain is at least the table's size, (2) the 95%
bootstrap interval of that gain (songs resampled, 10,000 draws, fixed seed) stays above zero, and (3) no song set
of ten or more songs loses more than 0.02 on its mean. Sections add: no set of ten or more loses more than 0.02 at 0.5 s.

Choices the rule leaves open, fixed here:
* The gain is pooled over the songs of the deciding sets (a bigger set weighs more), not a mean of set means.
* The songs counted are those either method has an estimate file for. A song one method has no answer for, or no
  value of that field, counts 0 for that method when the truth has the field.
* Beat scores are given plain and shifted. Shifted: one shift per song per method, the median offset of each
  estimated beat to its nearest true beat, removed from beats and bar lines alike; used only when it is at most
  200 ms, else none. The shifted score decides beats and bar lines.
* A capability the candidate never answers on any song (no section estimate in any file, say) is reported as "not
  offered", with no verdict, rather than as a loss of everything. A baseline that never answers still scores 0.
* Without --deciding every set present is included and the verdict is marked exploratory. With --deciding only
  the sets the table names count, and generated songs, the seven core real songs and holdout songs are out.
"""
import argparse
import json
import os
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "score"))
import score  # noqa: E402

DRAWS = 10_000
SEED = 20261223
MAX_SHIFT = 0.200
SET_LOSS = 0.02
MIN_SET = 10

# capability -> (measure, least gain, deciding sets, extra no-loss measure or None)
CAPABILITIES = {
    "beats": ("beatF", 0.05, ("aam", "cand", "jazz", "msx"), None),
    "bar lines": ("downbeatF", 0.08, ("aam", "cand", "jazz", "msx"), None),
    "tempo": ("tempoRight", 0.10, ("aam", "jazz", "msx"), None),
    "sections": ("boundaryF3", 0.08, ("aam", "jazz"), "boundaryF05"),
    "repeats": ("groupingF", 0.05, ("aam", "jazz"), None),
    "key": ("keyWeighted", 0.05, ("gs", "aam", "jazz"), None),
}
SHIFTED = ("beatF", "downbeatF")
# the truth field a measure needs, so a missing answer can count 0 only where the truth exists
NEEDS = dict(score.FAMILY_FIELD, tempoRight="tempo")


def beat_shift(truth_beats, est_beats):
    """Median offset of each estimated beat from its nearest true beat; 0 when it is over 200 ms or undefined."""
    if not truth_beats or not est_beats:
        return 0.0
    t, e = np.asarray(sorted(truth_beats), float), np.asarray(sorted(est_beats), float)
    d = e - t[np.abs(e[:, None] - t[None, :]).argmin(axis=1)]
    s = float(np.median(d))
    return s if abs(s) <= MAX_SHIFT else 0.0


def shifted_estimate(truth, est):
    """A copy of the estimate with its beats and bar lines moved by their own constant shift."""
    if est is None or not isinstance(est.get("beats"), list):
        return est, 0.0
    s = beat_shift(truth.get("beats") or [], est["beats"])
    out = dict(est, beats=[b - s for b in est["beats"]])
    if isinstance(est.get("downbeats"), list):
        out["downbeats"] = [b - s for b in est["downbeats"]]
    return out, s


def truth_has(truth, measure):
    f = NEEDS[measure]
    v = truth.get(f)
    if f in ("keys", "chords"):
        return bool(v)
    return v is not None


def song_values(truth, est, shift=False):
    """{measure: value or None}. None: the truth has no such field. 0: the truth has it and the method did not answer."""
    s = 0.0
    if shift:
        est, s = shifted_estimate(truth, est)
    res = score.score_song(truth, est)
    m = dict(res["measures"])
    m["tempoRight"] = 1.0 if res.get("tempo", {}).get("class") == "right" else 0.0
    out = {}
    for name in {x for c in CAPABILITIES.values() for x in (c[0], c[3]) if x}:
        out[name] = (m.get(name, 0.0) if truth_has(truth, name) else None)
    out["_shift"] = s
    return out


def bootstrap(gains, draws=DRAWS, seed=SEED):
    g = np.asarray(gains, float)
    if len(g) == 0:
        return None, None
    rng = np.random.default_rng(seed)
    means = g[rng.integers(0, len(g), size=(draws, len(g)))].mean(axis=1)
    lo, hi = np.percentile(means, [2.5, 97.5])
    return float(lo), float(hi)


def judge(rows, least, sets, extra=None):
    """rows: [(set, gainA_B, a, b, extra_gain)]. Returns the per-set table, pooled numbers and the verdict."""
    rows = [r for r in rows if r[0] in sets]
    per = {}
    for st in sorted({r[0] for r in rows}):
        rs = [r for r in rows if r[0] == st]
        d = {"n": len(rs), "meanA": float(np.mean([r[2] for r in rs])), "meanB": float(np.mean([r[3] for r in rs])),
             "gain": float(np.mean([r[1] for r in rs]))}
        if extra:
            d["extraGain"] = float(np.mean([r[4] for r in rs]))
        per[st] = d
    out = {"sets": per, "n": len(rows)}
    if not rows:
        out.update(meanGain=None, lo=None, hi=None, worstSet=None, clearly=False, failing="no songs to compare")
        return out
    gains = [r[1] for r in rows]
    lo, hi = bootstrap(gains)
    out.update(meanGain=float(np.mean(gains)), lo=lo, hi=hi)
    big = {k: v for k, v in per.items() if v["n"] >= MIN_SET}
    worst = min(big.items(), key=lambda kv: kv[1]["gain"], default=None)
    out["worstSet"] = {"set": worst[0], "gain": worst[1]["gain"]} if worst else None
    fails = []
    if out["meanGain"] < least:
        fails.append("mean gain %+.3f is under the least gain %.2f" % (out["meanGain"], least))
    if not lo > 0:
        fails.append("the 95%% interval [%+.3f, %+.3f] does not stay above zero" % (lo, hi))
    for k, v in sorted(big.items()):
        if v["gain"] < -SET_LOSS:
            fails.append("set %s loses %.3f on its mean (limit %.2f)" % (k, -v["gain"], SET_LOSS))
        if extra and v["extraGain"] < -SET_LOSS:
            fails.append("set %s loses %.3f at 0.5 s (limit %.2f)" % (k, -v["extraGain"], SET_LOSS))
    out["clearly"] = not fails
    out["failing"] = "; ".join(fails) if fails else None
    return out


OFFER_FIELD = {"beatF": "beats", "downbeatF": "downbeats", "tempoRight": "tempo", "boundaryF3": "sections",
               "groupingF": "sections", "keyWeighted": "keys"}


def offers(ests, measure):
    """True when any estimate of the method carries the field behind this measure."""
    f = OFFER_FIELD[measure]
    return any(e.get(f) is not None for e in ests.values())


def decide(truths, est_a, est_b, deciding=False, a_name="A", b_name="B"):
    """truths: {id: truth}; est_a, est_b: {id: estimate}. A song counts when either method has an estimate."""
    ids = sorted(i for i in truths if (i in est_a or i in est_b) and truths[i].get("use") != "holdout")
    if deciding:
        ids = [i for i in ids if truths[i].get("origin") != "generated" and score.set_of(truths[i]) != "core-real"]
    allsets = sorted({score.set_of(truths[i]) for i in ids})
    rep = {"a": a_name, "b": b_name, "deciding": deciding, "songs": len(ids), "capabilities": {}}
    cache = {}

    def vals(i, which, shift):
        k = (i, which, shift)
        if k not in cache:
            cache[k] = song_values(truths[i], (est_a if which == "a" else est_b).get(i), shift)
        return cache[k]

    for cap, (meas, least, dsets, extra) in CAPABILITIES.items():
        sets = dsets if deciding else tuple(allsets)
        variants = [("plain", False)] + ([("shifted", True)] if meas in SHIFTED else [])
        entry = {"measure": meas, "leastGain": least, "sets": list(sets), "variants": {},
                 "offeredByA": offers(est_a, meas), "offeredByB": offers(est_b, meas)}
        if not entry["offeredByB"]:
            entry["decidingVariant"] = "plain"
            rep["capabilities"][cap] = entry
            continue
        for vname, shift in variants:
            rows = []
            for i in ids:
                a, b = vals(i, "a", shift), vals(i, "b", shift)
                if a[meas] is None:
                    continue
                ex = (b[extra] - a[extra]) if extra else 0.0
                rows.append((score.set_of(truths[i]), b[meas] - a[meas], a[meas], b[meas], ex))
            entry["variants"][vname] = judge(rows, least, sets, extra)
        entry["decidingVariant"] = "shifted" if "shifted" in entry["variants"] else "plain"
        rep["capabilities"][cap] = entry
    return rep


def to_text(rep):
    L = ["Decision rule of 04-targets.md: %s (B) against %s (A). Songs counted: %d. %s" % (
        rep["b"], rep["a"], rep["songs"],
        "DECIDING sets only." if rep["deciding"] else "EXPLORATORY: every set present is included; not the decision."), ""]
    f = lambda x: "-" if x is None else "%+.3f" % x  # noqa: E731
    for cap, e in rep["capabilities"].items():
        L.append("== %s: %s, least gain %.2f, sets %s%s" % (
            cap, e["measure"], e["leastGain"], ", ".join(e["sets"]),
            " (the shifted score decides)" if e["decidingVariant"] == "shifted" else ""))
        if not e["offeredByB"]:
            L += ["  %s gives no answer for this on any song: not offered, no verdict." % rep["b"], ""]
            continue
        for vname, v in e["variants"].items():
            L.append("  [%s]" % vname)
            for st, d in v["sets"].items():
                L.append("    %-6s n=%-3d  A %.3f  B %.3f  gain %s%s" % (
                    st, d["n"], d["meanA"], d["meanB"], f(d["gain"]),
                    "  gain at 0.5 s %s" % f(d["extraGain"]) if "extraGain" in d else ""))
            L.append("    pooled n=%d  mean gain %s  95%% interval [%s, %s]  weakest set (n>=10) %s" % (
                v["n"], f(v["meanGain"]), f(v["lo"]), f(v["hi"]),
                "-" if not v["worstSet"] else "%s %s" % (v["worstSet"]["set"], f(v["worstSet"]["gain"]))))
            L.append("    clearly better: %s%s" % ("yes" if v["clearly"] else "no",
                                                   "" if v["clearly"] else "  (fails: %s)" % v["failing"]))
        L.append("")
    return "\n".join(L)


def load(songs_dirs, estimates, method, include=(), exclude=()):
    truths, ests = {}, {}
    for p in score.find_songs(songs_dirs, include, exclude):
        t = score._load_json(os.path.join(p, "truth.json"))
        truths[t["id"]] = t
        e = score.load_estimate(estimates, method, t["id"])
        if e is not None:
            ests[t["id"]] = e
    return truths, ests


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--songs", nargs="+", required=True)
    ap.add_argument("--estimates", required=True)
    ap.add_argument("--a", required=True, help="the baseline method (its folder under --estimates)")
    ap.add_argument("--b", required=True, help="the candidate")
    ap.add_argument("--deciding", action="store_true")
    ap.add_argument("--include", action="append", default=[])
    ap.add_argument("--exclude", action="append", default=[])
    ap.add_argument("--json")
    a = ap.parse_args(argv)
    truths, ea = load(a.songs, a.estimates, a.a, a.include, a.exclude)
    _, eb = load(a.songs, a.estimates, a.b, a.include, a.exclude)
    rep = decide(truths, ea, eb, a.deciding, a.a, a.b)
    print(to_text(rep))
    if a.json:
        with open(a.json, "w") as fh:
            json.dump(rep, fh, indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
