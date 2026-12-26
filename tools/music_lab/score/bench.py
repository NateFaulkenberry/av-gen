#!/usr/bin/env python3
"""How long song analysis takes, and how much memory and disk it uses, measured through `avgen serve` as an agent runs it.

    bench.py --avgen BUILD/src/avgen --model DIR --songs LAB/songs --out result.json [--detach] [--dry SONG_FOLDER]

Each run is a process of its own with a cache folder of its own, so "cold" is cold. Every case starts with one run that
is kept apart (the warm-up: it pays for the file cache and for Core ML preparing the model), then its repeats; the
result gives the median, least and most. Nothing is read from or written to the app's own folders. Needs a quiet Mac:
the idle share of the processor is measured before each process of ours starts, and `quiet` is false when it was once
under --min-idle. The GPU is not used.
--dry runs every step once on one short song, to see that the script works; its times mean nothing.
"""
import argparse
import json
import os
import re
import shutil
import statistics
import subprocess
import sys
import time

# name, song, repeats, sources on, what it stands for
CASES = [("song-12-stems", "r8-living-room-floor", 5, True, "4:25, 12 stems, every source"),
         ("song-12-stems-engine-only", "r8-living-room-floor", 5, False, "the same, no Beat This! and no Apple"),
         ("song-38-stems", "r3-lithium", 3, True, "5:17, 38 stems, every source")]
READS = [("audio.get_song_overview", {}), ("audio.find_events", {}), ("audio.compare_sections", {"a": "s2", "b": "s3"}),
         ("audio.get_timeline", {"sources": ["mix"], "features": ["rms"], "step": 1.0}),
         ("audio.get_timeline", {"sources": "ALL", "features": ["rms"], "step": 1.0, "values": "mean"}),
         ("audio.compare_stems", {"stems": "TWO"})]
READ_REPEATS = 7


def spread(values):
    values = [v for v in values if v is not None]
    if not values:
        return None
    return {"median": round(statistics.median(values), 3), "least": round(min(values), 3), "most": round(max(values), 3),
            "n": len(values)}


def idle_percent():
    """The whole machine's idle share over two seconds, while nothing of ours runs."""
    text = subprocess.run(["top", "-l", "2", "-n", "0", "-s", "2"], capture_output=True, text=True).stdout
    found = re.findall(r"CPU usage:.*?([\d.]+)% idle", text)
    return float(found[-1]) if found else 0.0


def agree(a, b):
    """The rule of 04-targets.md: the same section starts within half a second; here also the same key and tempo."""
    return (a["key"] == b["key"] and a["tempo"] == b["tempo"] and len(a["sections"]) == len(b["sections"])
            and all(abs(x - y) <= 0.5 for x, y in zip(a["sections"], b["sections"])))


def folder_mb(path):
    return sum(os.path.getsize(os.path.join(d, f)) for d, _, fs in os.walk(path) for f in fs) / 1e6


def make_project(song, path):
    audio = json.load(open(os.path.join(song, "truth.json")))["audio"]
    stems = [{"key": k, "label": v["label"], "role": v["role"], "file": os.path.join(song, v["file"])}
             for k, v in (audio.get("allStems") or audio["stems"]).items()]
    doc = {"format": "avgen-project", "version": 4, "parameters": {}, "routes": [],
           "assets": {"scene": {"kind": "orb"}, "audio": os.path.join(song, audio["mix"]), "stems": stems}}
    json.dump(doc, open(path, "w"))
    return [s["key"] for s in stems]


class Session:
    """One `avgen serve --stdio` process with the project open. Times are the client's: from the request to its answer."""
    def __init__(self, a, project, song, cache, sources_on, work):
        self.log_path = os.path.join(work, "avgen.log")
        env = dict(os.environ, AVGEN_ANALYSIS_CACHE=cache, AVGEN_PREFS_DIR=os.path.join(work, "prefs"),
                   AVGEN_BEAT_THIS_DIR=a.model, AVGEN_MUSIC_PROVIDERS="on" if sources_on else "off")
        self.idle, self.next = idle_percent(), 0
        self.err = open(self.log_path, "w")
        self.p = subprocess.Popen(["/usr/bin/time", "-l", a.avgen, "serve", "--stdio", "--root", work, "--read-root", song],
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=self.err, text=True, env=env)
        self.request("initialize", {"clientInfo": {"name": "bench", "version": "1"}})
        self.open_ms = self.tool("project.open", {"path": project})[1]

    def request(self, method, params):
        self.next += 1
        began = time.monotonic()
        self.p.stdin.write(json.dumps({"jsonrpc": "2.0", "id": self.next, "method": method, "params": params}) + "\n")
        self.p.stdin.flush()
        for line in self.p.stdout:
            m = json.loads(line)
            if m.get("id") == self.next:
                if "error" in m:
                    raise RuntimeError("%s: %s" % (method, m["error"]))
                return m["result"], (time.monotonic() - began) * 1000
        raise RuntimeError("avgen ended during %s: %s" % (method, open(self.log_path).read()[-1500:]))

    def tool(self, name, args):
        answer, ms = self.request("tools/call", {"name": name, "arguments": args})
        if not answer.get("success"):
            raise RuntimeError("%s: %s" % (name, json.dumps(answer)[:1000]))
        return answer, ms

    def close(self):
        """Ends the process; what its log and its exit say about it."""
        self.request("shutdown", {})
        self.p.stdin.close()
        self.p.wait(timeout=60)
        self.err.close()
        text = open(self.log_path).read()
        find = lambda pattern: next((float(m.group(1)) for m in [re.search(pattern, text)] if m), 0.0)
        return {"mixSeconds": find(r"analyzed .* frames in (\d+) ms") / 1000,
                "stemsSeconds": find(r"stems: analysed .* in (\d+) ms") / 1000,
                "peakMb": find(r"(\d+)\s+peak memory footprint") / 1e6}


def analysis_run(a, name, song, sources_on, work, keep):
    """A cold open and analysis, the answers stored, then the project opened again from the cache and read."""
    shutil.rmtree(work, ignore_errors=True)
    os.makedirs(work)
    cache, project = os.path.join(work, "cache"), os.path.join(work, "project.json")
    keys = make_project(song, project)
    before = os.path.getsize(project)
    session = Session(a, project, song, cache, sources_on, work)
    idle, cold_open = session.idle, session.open_ms / 1000
    began = time.monotonic()
    started = session.tool("audio.analyze_song", {})[0]
    record = session.tool("job.wait", {"id": started["job"], "timeoutMs": 600000})[0]["result"]
    analyse = time.monotonic() - began
    if record.get("timedOut") or record.get("state") not in ("done", "succeeded", "completed", "complete"):
        raise RuntimeError("%s: the analysis ended as %s" % (name, json.dumps(record)[:800]))
    cold = session.close()

    session = Session(a, project, song, cache, sources_on, work)
    latency = {}
    for tool, args in READS:
        label = tool + (" (all stems)" if "ALL" in args.values() else "")
        args = {k: (["mix"] + ["stem." + s for s in keys] if v == "ALL" else keys[:2] if v == "TWO" else v)
                for k, v in args.items()}
        answers = [session.tool(tool, args) for _ in range(READ_REPEATS)]
        latency[label] = {"ms": [ms for _, ms in answers], "bytes": len(json.dumps(answers[0][0]["result"]))}
    session.tool("audio.use_analysis", {})
    overview = session.tool("audio.get_song_overview", {})[0]["result"]
    session.tool("project.save", {})
    cached_open = session.open_ms / 1000
    warm = session.close()
    out = {"idlePercent": min(idle, session.idle), "coldOpenSeconds": cold_open, "mixSeconds": cold["mixSeconds"],
           "stemsSeconds": cold["stemsSeconds"], "analyseSongSeconds": analyse, "peakMb": cold["peakMb"],
           "cachedOpenSeconds": cached_open, "readPeakMb": warm["peakMb"], "cacheMb": folder_mb(cache),
           "projectGrowthKb": (os.path.getsize(project) - before) / 1000,
           "sources": {k: v.get("source") or v.get("reason") for k, v in overview.get("storedAnalysis", {}).items() if isinstance(v, dict)},
           "answer": {"tempo": (overview.get("tempo") or {}).get("bpm"), "key": (overview.get("key") or {}).get("value"),
                      "sections": [s["start"] for s in overview["sections"]]}}
    out["reads"] = latency
    if not keep:
        shutil.rmtree(work, ignore_errors=True)
    return out


def apple_alone(a, mix):
    """The helper is a program of its own, so its memory is not in avgen's."""
    helper = os.path.join(os.path.dirname(os.path.abspath(a.avgen)), "avgen_apple_music")
    if not os.path.exists(helper):
        return None
    began = time.monotonic()
    p = subprocess.run(["/usr/bin/time", "-l", helper, mix], capture_output=True, text=True)
    peak = re.search(r"(\d+)\s+peak memory footprint", p.stderr)
    return {"exit": p.returncode, "seconds": time.monotonic() - began, "peakMb": int(peak.group(1)) / 1e6 if peak else None}


def run(a):
    report = {"what": "song analysis benchmark (tools/music_lab/score/bench.py)", "dry": bool(a.dry), "finished": False,
              "started": time.strftime("%Y-%m-%d %H:%M"), "minIdlePercent": a.min_idle, "cases": {},
              "machine": {k: subprocess.run(["sysctl", "-n", n], capture_output=True, text=True).stdout.strip()
                          for k, n in (("chip", "machdep.cpu.brand_string"), ("memoryBytes", "hw.memsize"), ("macos", "kern.osproductversion"))}}

    def save():
        with open(a.out + ".part", "w") as f:
            json.dump(report, f, indent=1)
        os.replace(a.out + ".part", a.out)

    cases = [("dry", a.dry, 1, True, "dry run"), ("dry-engine-only", a.dry, 1, False, "dry run")] if a.dry else \
            [(n, os.path.join(a.songs, s), r, on, what) for n, s, r, on, what in CASES]
    try:
        for name, song, repeats, on, what in cases:
            song = os.path.abspath(song)
            runs, apple = [], []
            for i in range(repeats + 1):
                print("%s %s run %d of %d" % (time.strftime("%H:%M:%S"), name, i + 1, repeats + 1), flush=True)
                runs.append(analysis_run(a, name, song, on, os.path.join(a.work, name), False))
                if on:
                    audio = json.load(open(os.path.join(song, "truth.json")))["audio"]
                    apple.append(apple_alone(a, os.path.join(song, audio["mix"])))
                    if apple[-1] is None or apple[-1]["exit"] != 0:
                        raise RuntimeError("the Apple helper did not answer: %s" % apple[-1])
                warm = runs[1:]
                fields = [k for k, v in runs[0].items() if isinstance(v, (int, float))]
                report["cases"][name] = {
                    "what": what, "warmUp": {k: round(runs[0][k], 3) for k in fields},
                    "median": {k: spread([r[k] for r in warm]) for k in fields},
                    "readsMs": {t: dict(spread([m for r in warm for m in r["reads"][t]["ms"]]) or {}, bytes=v["bytes"])
                                for t, v in runs[0]["reads"].items()},
                    "sources": [r["sources"] for r in runs],
                    "sameAnswerEveryRun": all(agree(r["answer"], runs[0]["answer"]) for r in runs),
                    "answers": [r["answer"] for r in runs],
                    "appleHelper": {k: spread([x[k] for x in apple[1:]]) for k in ("seconds", "peakMb")} if on else None,
                    "quiet": all(r["idlePercent"] >= a.min_idle for r in runs)}
                save()
        report["finished"] = True
    except Exception as ex:
        report["error"] = "%s: %s" % (type(ex).__name__, ex)
    report["ended"] = time.strftime("%Y-%m-%d %H:%M")
    save()
    shutil.rmtree(a.work, ignore_errors=True)
    print(report.get("error") or "finished: " + a.out, flush=True)
    return 0 if report["finished"] else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--avgen", required=True)
    ap.add_argument("--model", required=True, help="the installed Beat This! folder (beat_this_model.json in it)")
    ap.add_argument("--songs")
    ap.add_argument("--out", required=True)
    ap.add_argument("--min-idle", type=float, default=85.0)
    ap.add_argument("--dry", metavar="SONG_FOLDER")
    ap.add_argument("--detach", action="store_true", help="carry on after the terminal closes; the log is OUT.log")
    a = ap.parse_args()
    if not a.dry and not a.songs:
        ap.error("--songs or --dry is needed")
    for k in ("avgen", "model", "out"):
        setattr(a, k, os.path.abspath(os.path.expanduser(getattr(a, k))))
    a.work = a.out + ".work"
    if a.detach:
        if os.fork():
            print("running; log %s.log, result %s" % (a.out, a.out), flush=True)
            os._exit(0)
        os.setsid()
        log = os.open(a.out + ".log", os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644)
        os.dup2(log, 1)
        os.dup2(log, 2)
        os.dup2(os.open(os.devnull, os.O_RDONLY), 0)
    return run(a)


if __name__ == "__main__":
    sys.exit(main())
