#!/usr/bin/env python3
"""Checks what an agent is told about a real song's stems against measurements made without AV Gen's code.

    stems_check.py --avgen BUILD/src/avgen --model DIR --songs LAB/songs --out result.json [--only ID]...

Two checks, asked through `avgen serve` exactly as an agent asks:

* audio.compare_stems. For every pair it returns (its 50 most telling) the share of onsets that land together, the lag and
  the relation are worked out again here: from the notes themselves where the song's truth has them (`onsets`), else from
  an onset detector of our own (spectral flux over 48 bands, peaks above a moving median). Also the bands both carry.
  Pairs that are the same performance by construction (two microphones or two channels of one take, KNOWN) must be told
  as together at no lag.
* audio.find_events, builds and drops, on songs with stems made for a build (BUILD_STEMS): how much of those stems'
  playing lies in a told build, and how many told builds touch none of them. The stems are what the artist named so; a
  build can also be made by other means, so a build outside them is a question, not an error.

Nothing is read from or written to the app's own folders. The GPU is not used.
"""
import argparse
import json
import os
import shutil
import subprocess
import sys

import numpy as np
import soundfile as sf

KNOWN = {"r4-take-five": [("drums_left", "drums_right"), ("piano_left", "piano_right")]}
BUILD_STEMS = {"r1-sodium": {"build": ["build_prc", "fill_build", "hh_build", "bgvox_build"],
                             "riser": ["rise", "reverse_sweep", "sweeps", "transistion"]},
               "r2-potassium": {"build": ["build"], "riser": ["sweep"]},
               "r3-lithium": {"build": ["edm_build", "snare_build"], "riser": []}}
BANDS = {"bass": (20, 150), "lowMid": (150, 400), "mid": (400, 2000), "highMid": (2000, 6000), "treble": (6000, 16000)}
WINDOW = 0.030
MAX_LAG = 0.250


class Engine:
    def __init__(self, avgen, model, work, song):
        env = {k: v for k, v in os.environ.items() if not k.startswith("AVGEN_")}
        env.update(AVGEN_ANALYSIS_CACHE=os.path.join(work, "cache"), AVGEN_PREFS_DIR=os.path.join(work, "prefs"),
                   AVGEN_BEAT_THIS_DIR=model)
        self.log = os.path.join(work, "avgen.log")
        self.p = subprocess.Popen(["nice", "-n", "10", avgen, "serve", "--stdio", "--root", work, "--read-root", song],
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=open(self.log, "w"), text=True, env=env)
        self.next = 0
        self.request("initialize", {"clientInfo": {"name": "stems_check", "version": "1"}})

    def request(self, method, params):
        self.next += 1
        self.p.stdin.write(json.dumps({"jsonrpc": "2.0", "id": self.next, "method": method, "params": params}) + "\n")
        self.p.stdin.flush()
        for line in self.p.stdout:
            m = json.loads(line)
            if m.get("id") == self.next:
                if "error" in m:
                    raise RuntimeError("%s: %s" % (method, m["error"]))
                return m["result"]
        raise RuntimeError("avgen ended during %s: %s" % (method, open(self.log).read()[-1500:]))

    def tool(self, name, args):
        answer = self.request("tools/call", {"name": name, "arguments": args})
        if not answer.get("success"):
            raise RuntimeError("%s: %s" % (name, json.dumps(answer)[:800]))
        return answer["result"]

    def close(self):
        self.request("shutdown", {})
        self.p.stdin.close()
        self.p.wait(timeout=60)


def spectrum(path):
    """(times, power per bin, frequencies): 2048 samples, 10 ms steps, mono."""
    info = sf.info(path)
    hop, size = int(round(info.samplerate * 0.01)), 2048
    window = np.hanning(size).astype(np.float32)
    rows, carry = [], np.zeros(size // 2, np.float32)
    with sf.SoundFile(path) as f:
        while True:
            block = f.read(info.samplerate * 20, dtype="float32", always_2d=True).mean(axis=1)
            data = np.concatenate([carry, block])
            if len(block) == 0:
                break
            n = (len(data) - size) // hop + 1
            if n <= 0:
                carry = data
                continue
            frames = np.lib.stride_tricks.sliding_window_view(data, size)[::hop][:n] * window
            rows.append((np.abs(np.fft.rfft(frames, axis=1)) ** 2 / (size * size / 16)).astype(np.float32))
            carry = data[n * hop:]
    power = np.concatenate(rows)
    return np.arange(len(power)) * hop / info.samplerate, power, np.fft.rfftfreq(size, 1 / info.samplerate)


def onsets_of(times, power, freqs):
    edges = np.geomspace(40, 16000, 49)
    bands = np.stack([power[:, (freqs >= a) & (freqs < max(b, a + freqs[1]))].sum(axis=1) for a, b in zip(edges, edges[1:])], 1)
    level = 10 * np.log10(bands + 1e-9)
    level = np.maximum(level, level.max() - 60)
    flux = np.concatenate([np.zeros(3), np.maximum(level[3:] - level[:-3], 0).mean(axis=1)])
    out, last = [], -1.0
    for i in range(3, len(flux) - 3):
        near = flux[max(0, i - 40):i + 40]
        if flux[i] >= flux[i - 3:i + 4].max() and flux[i] > max(1.5, np.median(near) + 0.25 * (near.max() - np.median(near)) + 0.5) \
                and times[i] - last > 0.05:
            out.append(times[i])
            last = times[i]
    return np.array(out)


def matched(s, l, lag, tolerance=WINDOW):
    used, n, i = set(), 0, 0
    for t in np.sort(s + lag):
        lo, hi = np.searchsorted(l, [t - tolerance, t + tolerance + 1e-9])
        free = [j for j in range(lo, hi) if j not in used]
        if free:
            used.add(min(free, key=lambda j: abs(l[j] - t)))
            n += 1
    return n


def relation(a, b, both, bpm):
    """(share, chance, lag of b after a in ms, word), or None with too few onsets."""
    if min(len(a), len(b)) < 12:
        return None
    s, l, sign = (a, b, 1) if len(a) <= len(b) else (b, a, -1)
    diffs = np.concatenate([l[(l >= t - MAX_LAG) & (l <= t + MAX_LAG)] - t for t in s])
    if len(diffs) == 0:
        return 0.0, 0.0, None, "unrelated"
    grid = np.arange(-MAX_LAG, MAX_LAG, 0.005)
    counts = np.array([np.sum(np.abs(diffs - g) <= WINDOW / 2) for g in grid]) - np.abs(grid) * 1e-3
    lag = float(np.median(diffs[np.abs(diffs - grid[int(np.argmax(counts))]) <= WINDOW / 2]))
    share = matched(s, l, lag) / len(s)
    # moved round inside the time both play, by plain times and by sixteenths of the published tempo
    total = sum(e - b0 for b0, e in both)
    if total < 0.5:
        return share, None, lag * 1000 * sign, "too little"
    starts = np.cumsum([0] + [e - b0 for b0, e in both])

    def moved(shift):
        out = []
        for t in s:
            k = next((i for i, (x, y) in enumerate(both) if x <= t < y), None)
            if k is None:
                out.append(t)
                continue
            at = (starts[k] + t - both[k][0] + shift) % total
            j = int(np.searchsorted(starts, at, side="right")) - 1
            out.append(both[min(j, len(both) - 1)][0] + at - starts[j])
        return np.array(out)
    shares = [np.mean([matched(moved(x), l, lag) for x in np.linspace(0.43, 7.9, 40)]) / len(s)]
    if bpm:
        shares.append(np.mean([matched(moved(k * 15.0 / bpm), l, lag) for k in range(-24, 25) if k]) / len(s))
    chance = float(max(shares))
    word = "together" if share - chance >= 0.2 and share >= 0.5 else "same grid" if share >= 0.4 else "unrelated"
    return share, chance, lag * 1000 * sign, word


def overlap(a, b):
    out = [(max(x[0], y[0]), min(x[1], y[1])) for x in a for y in b]
    return sorted((x, y) for x, y in out if y > x)


def in_spans(times, spans):
    keep = np.zeros(len(times), bool)
    for a, b in spans:
        keep |= (times >= a) & (times < b)
    return keep


def summary(rows):
    """Counts over the pairs both sides could judge. `sameVerdict` is strict: the two sides share the rule but not the onsets,
    so a pair near a limit may differ. `toldTogetherAboveChance` asks only whether the pair does coincide more than chance."""
    sure = [r for r in rows if r["own"] and r["own"]["chance"] is not None and r["told"] in ("together", "same grid", "unrelated")]
    told = [r for r in sure if r["told"] == "together"]
    gap = lambda r: r["own"]["share"] - r["own"]["chance"]
    lags = [(abs(r["toldLagMs"]), abs(r["toldLagMs"] - r["own"]["lagMs"])) for r in told
            if r["toldLagMs"] is not None and r["own"]["lagMs"] is not None]
    count = lambda pairs: {"pairs": len(pairs), "within15ms": sum(d <= 15 for _, d in pairs)}
    return {"pairsChecked": len(sure), "sameVerdict": sum((r["told"] == "together") == (r["own"]["relation"] == "together") for r in sure),
            "toldTogether": len(told), "toldTogetherAboveChance": sum(gap(r) >= 0.15 for r in told),
            "ownTogetherNotTold": sum(r["own"]["relation"] == "together" and r["told"] != "together" for r in sure),
            "lagUnder60ms": count([x for x in lags if x[0] <= 60]), "lagOver60ms": count([x for x in lags if x[0] > 60]),
            "pairsWithAWrongBand": sum(bool(r["bandsWrong"]) for r in rows), "pairsTold": len(rows)}


def check_song(a, folder, work):
    song = os.path.basename(folder)
    truth = json.load(open(os.path.join(folder, "truth.json")))
    audio = truth["audio"]
    stems = {k: os.path.join(folder, v["file"]) for k, v in (audio.get("allStems") or audio["stems"]).items()}
    activity = truth.get("activityAllStems") or truth.get("activity") or {}
    offset = (truth.get("masterAlignment") or {}).get("lagSeconds", 0.0)
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    project = os.path.join(work, "project.json")
    with open(project, "w") as f:
        json.dump({"format": "avgen-project", "version": 4, "parameters": {}, "routes": [],
                   "assets": {"scene": {"kind": "orb"}, "audio": os.path.join(folder, audio["mix"]),
                              "stems": [{"key": k, "label": k, "role": "other", "file": p} for k, p in stems.items()]}}, f)
    engine = Engine(a.avgen, a.model, work, folder)
    engine.tool("project.open", {"path": project})
    started = engine.tool("audio.analyze_song", {})
    if started.get("job"):
        engine.tool("job.wait", {"id": started["job"], "timeoutMs": 600000})
    engine.tool("audio.use_analysis", {})
    told = engine.tool("audio.compare_stems", {"limit": 50})
    for x, y in KNOWN.get(song, []):
        if not any({p["a"], p["b"]} == {x, y} for p in told["pairs"]):
            told["pairs"] += engine.tool("audio.compare_stems", {"stems": [x, y]})["pairs"]
    events = engine.tool("audio.find_events", {"types": ["build", "drop"], "limit": 200})["events"]
    engine.close()

    tempo = truth.get("tempo") or []
    tempo = tempo if isinstance(tempo, list) else [tempo]
    bpm = tempo[0]["bpm"] if len(tempo) == 1 and tempo[0].get("bpmEnd", tempo[0]["bpm"]) == tempo[0]["bpm"] else None
    spectra, rows = {}, []

    def measured(key):
        if key not in spectra:
            times, power, freqs = spectrum(stems[key])
            step = {n: power[:, (freqs >= lo) & (freqs < hi)].sum(axis=1) for n, (lo, hi) in BANDS.items()}
            notes = (truth.get("onsets") or {}).get(key)
            on = np.array(sorted(notes)) if notes else onsets_of(times, power, freqs)
            spectra[key] = (times, step, on, "notes" if notes else "sound")
        return spectra[key]
    for p in told["pairs"]:
        x, y = p["a"], p["b"]
        X, Y = measured(x), measured(y)
        # the files' own time: the engine is given the stems as they are, with no offset
        spans = [[(s - offset, e - offset) for s, e in activity.get(k, [[0, 1e9]])] for k in (x, y)]
        both = overlap(*spans)
        both = [(max(0, s), min(e, float(X[0][-1]))) for s, e in both]
        mine = relation(X[2], Y[2], both, bpm)
        shares = []
        for S in (X, Y):
            keep = in_spans(S[0], both)
            total = sum(v[keep].sum() for v in S[1].values()) or 1.0
            shares.append({n: float(v[keep].sum() / total) for n, v in S[1].items()})
        near = lambda n, limit: all(s[n] >= limit for s in shares)
        rows.append({"a": x, "b": y, "told": p["relation"], "toldTogether": p.get("together"), "toldLagMs": p.get("lagMs"),
                     "from": sorted({X[3], Y[3]}), "onsets": [len(X[2]), len(Y[2])],
                     "own": None if mine is None else {"share": round(mine[0], 2), "chance": None if mine[1] is None else round(mine[1], 2),
                                                       "lagMs": None if mine[2] is None else round(mine[2]), "relation": mine[3]},
                     # a band just at the limit may fall either way: only clear cases can be wrong
                     "bandsWrong": [n for n in BANDS if (n in p["sharedBands"] and not near(n, 0.15)) or
                                    (n not in p["sharedBands"] and near(n, 0.35) and p["overlapSec"] > 1)],
                     "sharedBands": p["sharedBands"]})
    out = {"pairs": rows, "events": events, "stems": len(stems)}
    out["summary"] = summary(rows)
    known = [r for r in rows if (r["a"], r["b"]) in KNOWN.get(song, []) or (r["b"], r["a"]) in KNOWN.get(song, [])]
    if known:
        out["known"] = [{k: r[k] for k in ("a", "b", "told", "toldTogether", "toldLagMs")} for r in known]
    if song in BUILD_STEMS:
        builds = [(e["start"], e["end"]) for e in events if e["type"] == "build"]
        drops = [e.get("at", e.get("start")) for e in events if e["type"] == "drop"]
        spans = [{"stem": k, "sort": sort, "start": round(s, 2), "end": round(e, 2),
                  "inABuild": round(sum(y - x for x, y in overlap([(s, e)], builds)) / (e - s), 2),
                  "dropWithin2s": any(abs(d - e) <= 2 for d in drops)}
                 for sort, keys in BUILD_STEMS[song].items() for k in keys for s, e in activity.get(k, [])]
        out["builds"] = {"told": [[round(s, 2), round(e, 2)] for s, e in builds], "drops": [round(d, 2) for d in drops],
                         "buildStemSpans": spans,
                         "buildSpansFound": sum(s["inABuild"] >= 0.5 for s in spans if s["sort"] == "build"),
                         "buildSpans": sum(s["sort"] == "build" for s in spans),
                         "toldBuildsTouchingThem": sum(bool(overlap([b], [(s["start"], s["end"]) for s in spans])) for b in builds)}
    if not a.keep:
        shutil.rmtree(work, ignore_errors=True)
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--avgen", required=True)
    ap.add_argument("--model", required=True)
    ap.add_argument("--songs", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--only", action="append", default=[])
    ap.add_argument("--keep", action="store_true", help="keep each song's work folder")
    a = ap.parse_args()
    for k in ("avgen", "model", "songs", "out"):
        setattr(a, k, os.path.abspath(os.path.expanduser(getattr(a, k))))
    report = json.load(open(a.out)) if os.path.exists(a.out) else {}
    for song in sorted(os.listdir(a.songs)):
        folder = os.path.join(a.songs, song)
        if song in report or (a.only and song not in a.only) or not os.path.exists(os.path.join(folder, "truth.json")):
            continue
        audio = json.load(open(os.path.join(folder, "truth.json")))["audio"]
        if len(audio.get("allStems") or audio.get("stems") or {}) < 2:
            continue
        try:
            report[song] = check_song(a, folder, a.out + ".work-" + song)
            print(song, json.dumps(report[song]["summary"]), flush=True)
        except Exception as ex:
            print(song, "FAILED", type(ex).__name__, ex, flush=True)
            continue
        with open(a.out, "w") as f:
            json.dump(report, f, indent=1)
    if report:
        print("all songs", json.dumps(summary([r for v in report.values() for r in v["pairs"]])))


if __name__ == "__main__":
    sys.exit(main())
