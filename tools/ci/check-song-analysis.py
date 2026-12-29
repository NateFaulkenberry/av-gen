#!/usr/bin/env python3
"""Analyses a short song made here with a built `avgen`, and checks which source answered each part.

    check-song-analysis.py AVGEN [--no-model]

The app carries two optional sources: the Beat This! model (beats, bar lines) and Apple's music analysis (section starts,
key), which needs macOS 27. This checks that a package answers with the model, that an older macOS gets the engine's own
sections and key together with the reason, and that nothing about a missing source stops the analysis. On macOS 27 Apple's
answer is reported, not demanded: a virtual Mac may not have what it needs. --no-model expects a build without the model.
No window and no GPU. Nothing is read from or written to the app's own folders.
"""
import argparse
import json
import math
import os
import platform
import shutil
import struct
import subprocess
import sys
import tempfile
import wave

RATE = 44100


def write_song(path, seconds=48, bpm=120.0):
    """A bass drum on every beat, a louder one on the bar, and a chord that changes with the section."""
    chords = [(261.6, 329.6, 392.0), (220.0, 261.6, 329.6), (174.6, 220.0, 261.6)]
    beat = 60.0 / bpm
    data = bytearray()
    for i in range(int(seconds * RATE)):
        t = i / RATE
        part = min(int(t / (seconds / 3)), 2)
        index, since = int(t / beat), t % beat
        drum = math.sin(2 * math.pi * 55 * since) * math.exp(-since * 18) * (0.6 if index % 4 == 0 else 0.4)
        click = math.sin(2 * math.pi * 1800 * since) * math.exp(-since * 120) * 0.2
        chord = sum(math.sin(2 * math.pi * f * t) for f in chords[part]) * (0.04, 0.09, 0.06)[part]
        data += struct.pack("<h", int(max(-1.0, min(1.0, drum + click + chord)) * 30000))
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(RATE)
        w.writeframes(bytes(data))


class Engine:
    def __init__(self, avgen, work):
        env = {k: v for k, v in os.environ.items() if not k.startswith("AVGEN_")}
        env.update(AVGEN_ANALYSIS_CACHE=os.path.join(work, "cache"), AVGEN_PREFS_DIR=os.path.join(work, "prefs"))
        self.log = os.path.join(work, "avgen.log")
        self.p = subprocess.Popen([avgen, "serve", "--stdio", "--root", work], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=open(self.log, "w"), text=True, env=env)
        self.next = 0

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
            raise RuntimeError("%s: %s" % (name, json.dumps(answer)[:1000]))
        return answer["result"]


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("avgen")
    ap.add_argument("--no-model", action="store_true")
    ap.add_argument("--work", help="an empty folder to work in (default: a temporary one, removed afterwards)")
    ap.add_argument("--macos", type=int, default=int(platform.mac_ver()[0].split(".")[0]), help=argparse.SUPPRESS)
    a = ap.parse_args()
    work = os.path.realpath(a.work or tempfile.mkdtemp(prefix="avgen-song-check-"))
    write_song(os.path.join(work, "song.wav"))
    project = os.path.join(work, "project.json")
    with open(project, "w") as f:
        json.dump({"format": "avgen-project", "version": 4, "parameters": {}, "routes": [],
                   "assets": {"scene": {"kind": "orb"}, "audio": os.path.join(work, "song.wav")}}, f)
    engine = Engine(a.avgen, work)
    engine.request("initialize", {"clientInfo": {"name": "check-song-analysis", "version": "1"}})
    engine.tool("project.open", {"path": project})
    started = engine.tool("audio.analyze_song", {})
    if started.get("job"):
        done = engine.tool("job.wait", {"id": started["job"], "timeoutMs": 600000})
        if done.get("timedOut"):
            raise RuntimeError("the analysis did not end in ten minutes")
    chosen = engine.tool("audio.use_analysis", {})
    engine.request("shutdown", {})
    engine.p.stdin.close()
    engine.p.wait(timeout=60)
    if not a.work:
        shutil.rmtree(work, ignore_errors=True)

    sources = chosen["sources"]
    why = {(p["part"], p["source"]): p["reason"] for p in chosen.get("passedOver", [])}
    print("macOS %d: %s" % (a.macos, json.dumps(sources)))
    for (part, source), reason in sorted(why.items()):
        print("  %s did not answer %s: %s" % (source, part, reason))
    wrong = []
    want = "engine" if a.no_model else "beat-this"
    if sources.get("beats") != want:
        wrong.append("the beats came from %s, not %s" % (sources.get("beats"), want))
    for part in ("sections", "key"):
        source = sources.get(part)
        if a.macos < 27 and source != "engine":
            wrong.append("%s came from %s; macOS %d has only the engine" % (part, source, a.macos))
        if source not in ("engine", "apple"):
            wrong.append("nothing answered: %s" % part)
        if a.macos < 27 and ("macOS 27" not in why.get((part, "apple"), "")):
            wrong.append("%s does not say that Apple's analysis needs macOS 27" % part)
    for w in wrong:
        print("check-song-analysis: FAIL: " + w, file=sys.stderr)
    print("check-song-analysis: " + ("failed" if wrong else "ok"))
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main())
