"""Shared helpers for the trial runners (E3 Beat This!, E4 Basic Pitch, E5 CLAP).

Each runner handles one song per child process, so the peak memory it reports belongs to that song alone, and a
crash or a long song cannot take the batch with it. A finished song is skipped, so a stopped run carries on.
"""
import fnmatch
import json
import os
import resource
import subprocess
import sys
import time

# the trial set: three public sets, the generated songs, and the core real songs except r3 (holdout)
TRIAL_INCLUDE = ["aam-*", "cand-*", "jazz-[0-9][0-9]", "msx-*", "g[0-9]-*", "r[1245678]-*"]


def peak_mb():
    return resource.getrusage(resource.RUSAGE_SELF).ru_maxrss / 1e6      # bytes on macOS


def select_songs(songs_dirs, include=None, exclude=()):
    """[(id, dir, truth)] of songs matching the globs; holdout songs are refused, whatever the globs say."""
    out = []
    for d in songs_dirs:
        for name in sorted(os.listdir(d)):
            p = os.path.join(d, name, "truth.json")
            if not os.path.isfile(p):
                continue
            if not any(fnmatch.fnmatch(name, g) for g in (include or TRIAL_INCLUDE)):
                continue
            if any(fnmatch.fnmatch(name, g) for g in exclude):
                continue
            with open(p) as f:
                t = json.load(f)
            if t.get("use") == "holdout":
                print("skipped (holdout)", name, flush=True)
                continue
            out.append((t["id"], os.path.join(d, name), t))
    return out


def audio_path(song_dir, truth, stem=None):
    a = truth["audio"]
    return os.path.join(song_dir, a["stems"][stem]["file"] if stem else a["mix"])


def tempo_from_beats(beats, duration):
    """One tempo segment from the median beat spacing; none when there are fewer than three beats."""
    if len(beats) < 3:
        return []
    ibi = sorted(b - a for a, b in zip(beats, beats[1:]))[(len(beats) - 1) // 2]
    bpm = 60.0 / ibi
    return [{"start": float(beats[0]), "end": float(beats[-1]), "bpm": round(bpm, 3), "bpmEnd": round(bpm, 3)}]


def drive(script, args, items, out_dir, name_of, extra=()):
    """Runs `script --one ...` per item in its own process, writes each stdout JSON to out_dir. Returns failures."""
    os.makedirs(out_dir, exist_ok=True)
    failed = 0
    for it in items:
        dest = os.path.join(out_dir, name_of(it) + ".json")
        if os.path.exists(dest) and not args.force:
            continue
        r = subprocess.run([sys.executable, "-I", script, "--one", *it_args(it), *extra],
                           capture_output=True, text=True)
        if r.returncode:
            failed += 1
            print("FAILED", name_of(it), r.stderr.strip()[-300:], flush=True)
            continue
        line = r.stdout.strip().splitlines()[-1]          # libraries may print before the JSON, which is the last line
        json.loads(line)
        with open(dest, "w") as f:
            f.write(line + "\n")
        print("ok", name_of(it), flush=True)
    return failed


def it_args(it):
    return [str(x) for x in it]


class Timer:
    def __enter__(self):
        self.t = time.perf_counter()
        return self

    def __exit__(self, *a):
        self.seconds = time.perf_counter() - self.t
