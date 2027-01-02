#!/usr/bin/env python3
"""The lab runner (ADR-2232): lab cases and benchmarks through avgen's public flags only, one record per run.

    python3 tools/labs/run.py cases volumetric --cases 1-6 --out <dir>             # render each case, hash it
    python3 tools/labs/run.py bench cel=tests/fixtures/live-stages/cel-dream.json \\
        lab=volumetric:3 --reps 3 --out <dir>                                       # interleaved GPU benchmark
    python3 tools/labs/run.py noise <specs...> --reps 3 --out <dir>                 # the same, read as a noise floor
    python3 tools/labs/run.py stats <dir>/results.json                              # re-read a run
    python3 tools/labs/run.py paths integration:106 --out <dir>                     # every headless path (ADR-2233)
    python3 tools/labs/run.py gate --ref <main build>/src/avgen --out <dir>          # set R md5s: the Stage C gate
    python3 tools/labs/run.py noise $(python3 tools/labs/run.py --print-set-r-noise) --reps 3 --out <dir>

Every row is `avgen-lab-run/1`, appended to <out>/results.json with the run's header (pwd, HEAD, dirty count, load).

The method it encodes (plan section 2, rule 8, and docs/testing.md), so that nobody has to remember it:
  * the exit code is the BINARY's, captured per run, never a wrapper's or a pipeline's (testing.md 18);
  * benchmarks drop `--warmup-frames` (60) and measure `--frames` (200) at a fixed quality level -- never `auto`,
    because the ladder moves; arms are INTERLEAVED rep by rep (testing.md 19), and medians and p95 are of GPU TOTALS
    (`gpuMs`), not pass labels;
  * a pipeline compiled inside the measured window makes the rep `valid: false` (the frame paid a compile);
  * a pass whose timestamp slot came back unwritten is reported as unwritten (the record's `unwrittenSlots`), never as
    0 ms -- on this Dawn/Metal path every compute pass's slot is unwritten;
  * the noise floor of an arm is the spread of its rep medians, and a difference smaller than twice it is no change.

GPU work needs the machine lock, and so does the CPU suite: `avgen_tests` encodes video through the frameworks the GPU
work uses (docs/testing.md 29). Run this under tools/gpu-lock.sh, one hold for the whole batch. It refuses to run a GPU
command or a test binary unless the lock's holder is this process or one of its ancestors (src/api/gpu_lock.hpp's
rule), and every row records the holder. There is no exemption: renders and live profiles take the mkdir lock
themselves, and outside a FIFO hold they would jump the ticket queue. Standard library only.

    python3 tools/labs/run.py suite both --midi-protocol --out <dir>              # the merge gate's two suites
"""
import argparse
import csv
import hashlib
import json
import os
import re
import shutil
import statistics
import subprocess
import sys
import time

FORMAT = "avgen-lab-run/1"
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


# ---- conditions ------------------------------------------------------------------------------------------------------

def git(*args):
    try:
        return subprocess.run(["git", "-C", ROOT, *args], capture_output=True, text=True, check=False).stdout.strip()
    except OSError:
        return ""


def load_average():
    try:
        return [round(x, 2) for x in os.getloadavg()]
    except OSError:
        return None


def lock_holder():
    """Who holds the machine GPU lock: {pid, holder} as tools/gpu-lock.sh wrote them, or None."""
    try:
        with open(os.path.join(lock_dir(), "pid")) as f:
            pid = int(f.read().strip())
    except (OSError, ValueError):
        return None
    try:
        with open(os.path.join(lock_dir(), "holder")) as f:
            name = f.read().strip()
    except OSError:
        name = ""
    return {"pid": pid, "holder": name}


def header():
    dirty = git("status", "--porcelain")
    return {"pwd": ROOT, "head": git("rev-parse", "--short", "HEAD"),
            "dirty": len([l for l in dirty.splitlines() if l.strip()]), "load": load_average(),
            "started": time.strftime("%Y-%m-%dT%H:%M:%S"), "gpuLock": lock_holder()}


def lock_dir():
    return os.path.join(os.environ.get("TMPDIR", "/tmp"), "avgen-gpu.lock")


def ancestors():
    out, pid = [], os.getpid()
    for _ in range(64):
        out.append(pid)
        try:
            ppid = int(subprocess.run(["ps", "-o", "ppid=", "-p", str(pid)], capture_output=True, text=True).stdout)
        except ValueError:
            break
        if ppid <= 1 or ppid == pid:
            break
        pid = ppid
    return out


def require_lock(args, cpu_suite=False):
    # No exemption, for anything (coordinator, 2026-11-29): every command here renders, profiles or runs a test binary,
    # and `avgen --render`, `--live-profile`, `call render.start` and the API host take the machine's mkdir lock
    # themselves -- outside a FIFO hold they jump tools/gpu-lock.sh's ticket queue. The CPU suite is GPU work too
    # (docs/testing.md 29). So the lock must be held by this process or an ancestor, always.
    try:
        with open(os.path.join(lock_dir(), "pid")) as f:
            holder = int(f.read().strip())
    except (OSError, ValueError):
        sys.exit("run.py: the GPU lock is not held. Run under tools/gpu-lock.sh (one FIFO hold for the batch); there is "
                 "no exemption")
    if holder not in ancestors():
        sys.exit(f"run.py: the GPU lock is held by pid {holder}, not by this process or its parents; waiting for it is "
                 "tools/gpu-lock.sh's job, so run under it")


# ---- statistics ------------------------------------------------------------------------------------------------------

def percentile(values, p):
    v = sorted(values)
    if not v:
        return None
    k = (len(v) - 1) * p
    f = int(k)
    c = min(f + 1, len(v) - 1)
    return v[f] + (v[c] - v[f]) * (k - f)


def trace_stats(path):
    """The measured ('m') rows of a --live-profile headless trace."""
    with open(path) as f:
        rows = [r for r in csv.DictReader(f) if r.get("phase") == "m"]
    if not rows:
        return {"available": False, "reason": "no measured rows in the trace"}
    gpu = [float(r["gpuMs"]) for r in rows if float(r["gpuMs"]) >= 0.0]
    out = {
        "frames": len(rows),
        "gpuP50": percentile(gpu, 0.5) if gpu else None,
        "gpuP95": percentile(gpu, 0.95) if gpu else None,
        "frameP50": percentile([float(r["frameMs"]) for r in rows], 0.5),
        "cpuWorkP50": percentile([float(r["cpuWorkMs"]) for r in rows], 0.5),
        "compilesInWindow": int(rows[-1]["compiles"]) - int(rows[0]["compiles"]),
        "gpuTimedFrames": len(gpu),
    }
    if "unwrittenSlots" in rows[0]:
        out["framesWithUnwrittenSlots"] = sum(1 for r in rows if int(r["unwrittenSlots"]) > 0)
    return out


# ---- running avgen ---------------------------------------------------------------------------------------------------

def avgen_binary(args):
    return os.path.join(ROOT, args.bin, "src", "avgen") if not os.path.isabs(args.bin) else os.path.join(args.bin, "src", "avgen")


def run_avgen(argv, log_path):
    start = time.time()
    with open(log_path, "w") as log:
        proc = subprocess.run(argv, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT)
    # The binary's own exit code: subprocess.run returns it directly, no shell and no pipe in between.
    return proc.returncode, round(time.time() - start, 2)


def grep_log(path, pattern):
    rx = re.compile(pattern)
    with open(path, errors="replace") as f:
        for line in f:
            m = rx.search(line)
            if m:
                yield m


def file_digests(folder):
    out = []
    if not os.path.isdir(folder):
        return out
    for name in sorted(os.listdir(folder)):
        p = os.path.join(folder, name)
        if os.path.isfile(p) and name.lower().endswith((".png", ".exr")):
            with open(p, "rb") as f:
                out.append({"file": name, "md5": hashlib.md5(f.read()).hexdigest()})
    return out


def parse_range(text):
    if text in (None, "", "all"):
        return None
    out = set()
    for part in text.split(","):
        if "-" in part:
            a, b = part.split("-", 1)
            out.update(range(int(a), int(b) + 1))
        else:
            out.add(int(part))
    return out


def load_cases(lab):
    path = os.path.join(ROOT, "tests/fixtures", "labs", lab, "cases.json")
    with open(path) as f:
        doc = json.load(f)
    if doc.get("format") != "avgen-lab-cases":
        sys.exit(f"run.py: {path} is not an avgen-lab-cases file")
    return doc["cases"]


def append(out_dir, row):
    path = os.path.join(out_dir, "results.json")
    doc = {"format": FORMAT, "rows": []}
    if os.path.exists(path):
        with open(path) as f:
            doc = json.load(f)
    doc["rows"].append(row)
    with open(path, "w") as f:
        json.dump(doc, f, indent=1)
        f.write("\n")


# ---- commands --------------------------------------------------------------------------------------------------------

# Labs whose frame at t still depends on whether the engine played or sought there (ADR-2233's [gpu][headless-paths]
# test fails on them: the crowd's drawn pose or position, 0.5-1% of pixels, reported to Agent 3 on 2026-11-28). Their
# cases are rendered by PLAYING from 0 -- `--range 0:t`, keeping the last frame -- until that is fixed, so a case's
# reference does not depend on the bug. Remove a lab from here in the commit that makes its seek equal its play.
# lighting and shadow (2026-11-28, labs-2 gate): their fixtures' frame at t also depends on the path -- lighting 0.045%
# of pixels (max 42 levels), shadow 0.59% (max 43) -- root cause not investigated (exposure metering and shadow/AO
# history are the suspects), reported to the coordinator.
PLAY_FROM_ZERO = {"crowd", "integration", "lighting", "shadow"}
# Single cases, "<lab>:<n>", for a lab whose other cases seek cleanly (raytracing 14 has particles: by design).
PLAY_FROM_ZERO_CASES = {"raytracing:14"}


def cmd_cases(args):
    require_lock(args)
    os.makedirs(args.out, exist_ok=True)
    wanted = parse_range(args.cases)
    hdr = header()
    failures = 0
    for case in load_cases(args.lab):
        n = case["number"]
        if wanted is not None and n not in wanted:
            continue
        tag = f"{args.lab}-{n}"
        row = {"format": FORMAT, "kind": "case", "case": f"{args.lab}:{n}", "title": case.get("title"), **hdr}
        if case.get("blockedBy"):
            row.update({"available": False, "reason": f"blocked by {case['blockedBy']}"})
            append(args.out, row)
            continue
        frames = os.path.join(args.out, tag)
        argv = [avgen_binary(args), "--headless", "--lab-case", f"{args.lab}:{n}", "--render", frames]
        play = (args.lab in PLAY_FROM_ZERO or f"{args.lab}:{n}" in PLAY_FROM_ZERO_CASES) and \
            case.get("timeSeconds", 0.0) > 0.0
        if play:
            fps = case.get("fps", 60.0)
            t = case["timeSeconds"]
            argv += ["--range", f"0:{t + 0.5 / fps:.6f}"]  # every frame from 0 up to and including t; the last is t
        if args.camera:
            argv += ["--camera", args.camera]
        rc, seconds = run_avgen(argv, os.path.join(args.out, tag + ".log"))
        hashes = [m.group(1) for m in grep_log(os.path.join(args.out, tag + ".log"), r"sequence hash ([0-9a-f]{16})")]
        camera = [m.group(1) for m in grep_log(os.path.join(args.out, tag + ".log"), r"render: through (.*)$")]
        digests = file_digests(frames)
        if play:
            digests = [d for d in digests if d["file"].endswith(".png")][-1:]  # the frame at t
        row.update({"argv": argv[1:], "exit": rc, "seconds": seconds, "sequenceHash": hashes[-1] if hashes else None,
                    "camera": camera[-1] if camera else "film", "frames": digests,
                    "history": "play from 0 (PLAY_FROM_ZERO)" if play else "seek", "loadAfter": load_average()})
        failures += rc != 0
        append(args.out, row)
        print(f"{tag}: exit {rc}, hash {row['sequenceHash']}, through {row['camera']}, {seconds} s")
    return 1 if failures else 0


def parse_spec(text):
    """name=<project | composition | lab:case>[@start seconds]"""
    if "=" not in text:
        sys.exit(f"run.py: a bench spec is name=<project or lab:case>[@start], got '{text}'")
    name, target = text.split("=", 1)
    start = None
    if "@" in target:
        target, at = target.rsplit("@", 1)
        start = float(at)
    return name, target, start


def bench_rows(args, purpose):
    require_lock(args)
    os.makedirs(args.out, exist_ok=True)
    if args.quality == "auto":
        sys.exit("run.py: --quality auto moves during the run; name a level (ultra, high, medium, low, emergency)")
    specs = [parse_spec(s) for s in args.specs]
    hdr = header()
    measure = args.frames / args.fps
    rows = []
    reps = ["warm"] + [f"rep{r}" for r in range(1, args.reps + 1)]
    for rep in reps:  # interleaved: every arm once, then every arm again
        for name, target, spec_start in specs:
            if not re.fullmatch(r"[a-z0-9-]+:\d+", target) and not os.path.exists(os.path.join(ROOT, target)):
                # A generated scene a worktree does not have (Rainbow World's GLBs are never linked: ADR-2234) is NOT
                # RUN, with the reason -- never a failure, and never a number.
                if rep == "warm":
                    row = {"format": FORMAT, "kind": purpose, "arm": name, "available": False, **hdr,
                           "reason": f"{target} is absent (generated; tools/link-generated-scenes.sh or its build.py)"}
                    append(args.out, row)
                    print(f"{name}: NOT RUN ({row['reason']})")
                continue
            argv = [avgen_binary(args), "--live-profile", "--mode", "headless"]
            if re.fullmatch(r"[a-z0-9-]+:\d+", target):
                lab, n = target.split(":")
                case = next((c for c in load_cases(lab) if c["number"] == int(n)), None)
                if case is None:
                    sys.exit(f"run.py: no case {target}")
                fixture = case["fixture"]
                argv += ["--composition" if fixture.endswith(".scene.json") else "--project", fixture]
                start = spec_start if spec_start is not None else args.start if args.start is not None else \
                    case.get("timeSeconds", 0.0)
                if isinstance(case.get("camera"), str):
                    argv += ["--camera", case["camera"]]
                elif isinstance(case.get("camera"), dict):
                    e, a = case["camera"]["eye"], case["camera"]["aim"]
                    argv += ["--camera-pose", ",".join(f"{x:g}" for x in [*e, *a])]
            else:
                argv += ["--composition" if target.endswith(".scene.json") else "--project", target]
                start = spec_start if spec_start is not None else args.start if args.start is not None else 0.0
            if args.camera:
                argv += ["--camera", args.camera]
            tag = f"{name}-{rep}"
            trace = os.path.join(args.out, tag + ".csv")
            record = os.path.join(args.out, tag + ".json")
            warm = rep == "warm"
            argv += ["--size", args.size, "--target-fps", f"{args.fps:g}", "--start", f"{start:g}",
                     "--warmup-frames", "10" if warm else str(args.warmup_frames),
                     "--measure", "1" if warm else f"{measure:.4f}", "--quality", args.quality, "--no-audio",
                     "--no-text", "--json", record, "--trace", trace]
            load_before = load_average()
            rc, seconds = run_avgen(argv, os.path.join(args.out, tag + ".log"))
            load_after = load_average()
            # Timing on a loaded machine is not acceptance evidence (coordinator, 2026-11-28): the 1-minute load either
            # side of the run must be at or under --max-load, or the rep is recorded and marked.
            load_ok = all(l is not None and l[0] <= args.max_load for l in (load_before, load_after))
            row = {"format": FORMAT, "kind": purpose, "arm": name, "rep": rep, "argv": argv[1:], "exit": rc,
                   "seconds": seconds, **hdr, "loadBefore": load_before, "loadAfter": load_after,
                   "maxLoad": args.max_load, "loadOk": load_ok}
            if warm:
                row.update({"available": False, "reason": "the pipeline-compile run, discarded by design"})
            elif rc != 0:
                row.update({"available": False, "reason": f"avgen exited {rc}"})
            else:
                row.update(trace_stats(trace))
                try:
                    with open(record) as f:
                        rec = json.load(f)
                    row["unwrittenSlots"] = rec.get("unwrittenSlots",
                                                    {"available": False, "reason": "a record from before ADR-2232"})
                except (OSError, ValueError) as e:
                    row["unwrittenSlots"] = {"available": False, "reason": str(e)}
                row["valid"] = row.get("compilesInWindow", 1) == 0 and load_ok
                if row.get("compilesInWindow", 1) != 0:
                    row["reason"] = f"{row.get('compilesInWindow')} pipeline(s) compiled inside the measured window"
                elif not load_ok:
                    row["reason"] = (f"1-minute load {load_before and load_before[0]} -> {load_after and load_after[0]} "
                                     f"above --max-load {args.max_load}: not acceptance evidence")
            append(args.out, row)
            rows.append(row)
            print(f"{tag}: exit {rc}, gpu p50 {row.get('gpuP50')}, p95 {row.get('gpuP95')}, "
                  f"compiles {row.get('compilesInWindow')}, {seconds} s, load {row['loadAfter']}")
    return rows


def summarise(rows, out_dir):
    by_arm = {}
    for r in rows:
        if r.get("gpuP50") is not None:
            by_arm.setdefault(r["arm"], []).append(r)
    summary = []
    for arm, rs in by_arm.items():
        p50 = [r["gpuP50"] for r in rs]
        med = statistics.median(p50)
        spread = max(p50) - min(p50)
        summary.append({"format": FORMAT, "kind": "noise-floor", "arm": arm, "reps": len(rs),
                        "gpuP50OfReps": round(med, 3), "gpuP50Min": round(min(p50), 3), "gpuP50Max": round(max(p50), 3),
                        "repSpreadMs": round(spread, 3), "repSpreadPct": round(100.0 * spread / med, 1) if med else None,
                        "noChangeBandMs": round(2.0 * spread, 3),
                        "allValid": all(r.get("valid") for r in rs),
                        "loadRange": [min(r["loadBefore"][0] for r in rs if r.get("loadBefore")),
                                      max(r["loadAfter"][0] for r in rs if r.get("loadAfter"))],
                        "gpuP95OfReps": round(statistics.median([r["gpuP95"] for r in rs]), 3)})
    for s in summary:
        append(out_dir, s)
        print(f"{s['arm']}: GPU p50 {s['gpuP50OfReps']} ms over {s['reps']} reps "
              f"({s['gpuP50Min']}-{s['gpuP50Max']}, spread {s['repSpreadPct']}%), "
              f"no-change band +-{s['noChangeBandMs']} ms, all valid {s['allValid']}")
    return summary


def cmd_bench(args):
    rows = bench_rows(args, "bench")
    summarise(rows, args.out)
    return 1 if any(r["exit"] != 0 for r in rows) else 0


def cmd_noise(args):
    if args.reps < 3:
        sys.exit("run.py noise: a spread needs at least 3 reps")
    rows = bench_rows(args, "noise")
    summarise(rows, args.out)
    return 1 if any(r["exit"] != 0 for r in rows) else 0


def case_by_spec(spec):
    lab, n = spec.split(":")
    case = next((c for c in load_cases(lab) if c["number"] == int(n)), None)
    if case is None:
        sys.exit(f"run.py: no case {spec}")
    return lab, int(n), case


def film_flags(case):
    """The case as flags, WITHOUT its camera: the frame every path can draw today (the API's camera input is ADR-2206)."""
    fx = case["fixture"]
    argv = ["--headless", "--composition" if fx.endswith(".scene.json") else "--project", fx,
            "--size", f"{case['size'][0]}x{case['size'][1]}", "--fps", f"{case.get('fps', 60):g}",
            "--range", f"{case['timeSeconds']:g}:{case['timeSeconds']:g}"]
    if case.get("tier"):
        argv += ["--tier", case["tier"]]
    return argv


def png_md5(path):
    with open(path, "rb") as f:
        return hashlib.md5(f.read()).hexdigest()


def cmd_paths(args):
    """ADR-2233: one lab case through every public headless path. The offline paths must agree byte for byte (the CLI's
    seek, the API's seek and its play); the live paths are another image by design and must run clean."""
    require_lock(args)
    os.makedirs(args.out, exist_ok=True)
    lab, n, case = case_by_spec(args.case)
    tag = f"{lab}-{n}"
    if lab == "raytracing" and n in RT_PATHS_EXCLUDED:
        append(args.out, {"format": FORMAT, "kind": "paths", "case": args.case, "available": False,
                          "reason": RT_PATHS_EXCLUDED[n], **header()})
        print(f"{args.case}: not a paths case ({RT_PATHS_EXCLUDED[n]})")
        return 0
    hdr = header()
    w, h = case["size"]
    fps = case.get("fps", 60)
    t = case["timeSeconds"]
    fx = os.path.join(ROOT, case["fixture"])
    out = os.path.abspath(args.out)
    results = {}
    # 1. the CLI's render job (it seeks), film camera
    d = os.path.join(out, tag + "-cli")
    rc, sec = run_avgen([avgen_binary(args)] + film_flags(case) + ["--render", d], d + ".log")
    pngs = sorted(f for f in os.listdir(d) if f.endswith(".png")) if os.path.isdir(d) else []
    results["cli-seek"] = {"exit": rc, "seconds": sec, "md5": png_md5(os.path.join(d, pngs[0])) if pngs else None}
    # 2, 3. the API through `avgen call`, seeking and playing. The API opens projects only, so a composition fixture is
    # wrapped in a one-line project that names it (absolute path; nothing else set).
    api_project = fx
    if fx.endswith(".scene.json"):
        api_project = os.path.join(out, tag + ".project.json")
        with open(api_project, "w") as f:
            json.dump({"format": "avgen-project", "version": 4,
                       "assets": {"scene": {"kind": "composition", "path": fx}}}, f)
    for history in ("seek", "play"):
        png = os.path.join(out, f"{tag}-api-{history}.png")
        calls = os.path.join(out, f"{tag}-api-{history}.calls.json")
        with open(calls, "w") as f:
            json.dump([{"tool": "render.capture", "arguments": {"time": t, "fps": fps, "width": w, "height": h,
                                                                "history": history, "path": png}},
                       {"tool": "job.wait", "arguments": {"id": "job-1", "timeoutMs": 1800000}}], f)
        rc, sec = run_avgen([avgen_binary(args), "call", "--calls", calls, "--project", api_project, "--write-root", out,
                             "--read-root", os.path.dirname(fx)],
                            os.path.join(out, f"{tag}-api-{history}.log"))
        results["api-" + history] = {"exit": rc, "seconds": sec, "md5": png_md5(png) if os.path.exists(png) else None}
    # 4. the live profile, headless (live quality levels: a different image, run for its exit code and its errors)
    live = os.path.join(out, tag + "-live.png")
    argv = [avgen_binary(args), "--live-profile", "--mode", "headless",
            "--composition" if fx.endswith(".scene.json") else "--project", fx, "--size", f"{w}x{h}",
            "--target-fps", "30", "--start", f"{t:g}", "--warmup-frames", "10", "--measure", "1", "--quality", "low",
            "--no-audio", "--no-text", "--capture", live]
    log = os.path.join(out, tag + "-live.log")
    rc, sec = run_avgen(argv, log)
    results["live-profile-low"] = {"exit": rc, "seconds": sec,
                                   "gpuValidationErrors": sum(1 for _ in grep_log(log, r"wgpu validation"))}
    offline = [results[k]["md5"] for k in ("cli-seek", "api-seek", "api-play")]
    row = {"format": FORMAT, "kind": "paths", "case": args.case, "camera": "film (the API's camera input is ADR-2206)",
           **hdr, "paths": results, "offlineAgree": offline[0] is not None and len(set(offline)) == 1,
           "seekEqualsPlay": results["api-seek"]["md5"] is not None and
                             results["api-seek"]["md5"] == results["api-play"]["md5"],
           "liveClean": results["live-profile-low"]["exit"] == 0 and
                        results["live-profile-low"]["gpuValidationErrors"] == 0}
    append(args.out, row)
    print(f"{args.case}: offline paths agree {row['offlineAgree']} (seek = play {row['seekEqualsPlay']}), "
          f"live clean {row['liveClean']}: {json.dumps(results)}")
    return 0 if row["offlineAgree"] and row["liveClean"] else 1


# Neon Dreams is a private project, not in the repository; unset, its rows fail as a missing file.
ND_PROJECT = os.path.join(os.environ.get("AVGEN_NEON_DREAMS_DIR", "neon-dreams"), "scene", "neon-dreams.json")
# ---- set R: the Stage C merge gate's reference scenes (Stage A report 3.8) ---------------------------------------------
#
# Film md5s, main against branch, at 960x540 and 30 fps: Neon Dreams over three ranges plus Liminal, Cel Dream and the
# Audio Response Lab (the Draft addendum's A6 set). `[generated]` entries are skipped with a reason when absent.
SET_R = [
    ("nd-8", ND_PROJECT, "8:9", True),
    ("nd-25", ND_PROJECT, "25:26.5", True),
    ("nd-45", ND_PROJECT, "45:46.5", True),
    ("liminal", "tests/fixtures/rooms/liminal.json", "10:12", False),
    ("cel", "tests/fixtures/live-stages/cel-dream.json", "10:12", False),
    ("arl", "tests/fixtures/response-board/audio-response-lab.json", "2:4", False),
]
# The noise-floor set: name=project@start, as `noise` takes them.
SET_R_NOISE = [f"nd={ND_PROJECT}@45", "liminal=tests/fixtures/rooms/liminal.json@20",
               "arl=tests/fixtures/response-board/audio-response-lab.json@20",
               "cel=tests/fixtures/live-stages/cel-dream.json@20", "glowmere=tests/fixtures/landscape/terrain.json@20",
               "rainbow=tests/fixtures/painted-sky/rainbow-world.json@60",
               "mg=tests/fixtures/beat-terrain/musical-geography-live.json@60"]


def frame_md5s(folder):
    return [d["md5"] for d in file_digests(folder) if d["file"].endswith(".png")]


def cmd_gate(args):
    """Set R, film md5s: every frame the branch draws must equal main's. Exit 0 only if every scene is IDENTICAL."""
    require_lock(args)
    os.makedirs(args.out, exist_ok=True)
    hdr = header()
    ref = os.path.abspath(args.ref)
    if not os.path.isfile(ref):
        sys.exit(f"run.py gate: no reference binary at {ref}; build main and point --ref at its src/avgen")
    ok = True
    for name, project, rng, generated in SET_R:
        row = {"format": FORMAT, "kind": "gate-md5", "scene": name, "project": project, "range": rng, **hdr,
               "ref": ref, "refVersion": subprocess.run([ref, "--version"], capture_output=True, text=True).stdout.strip()}
        if not os.path.exists(os.path.join(ROOT, project)):
            row.update({"available": False, "verdict": "NOT RUN",
                        "reason": f"{project} is absent (generated: tools/link-generated-scenes.sh)"})
            append(args.out, row)
            print(f"{name}: NOT RUN ({row['reason']})")
            ok = ok and not args.require_all
            continue
        md5 = {}
        for arm, binary in (("ref", ref), ("new", avgen_binary(args))):
            d = os.path.join(os.path.abspath(args.out), f"{name}-{arm}")
            rc, sec = run_avgen([binary, "--headless", "--project", project, "--render", d, "--format", "png",
                                 "--range", rng, "--size", "960x540", "--fps", "30"], d + ".log")
            row[f"exit{arm.title()}"] = rc
            md5[arm] = frame_md5s(d)
        same = bool(md5["new"]) and md5["new"] == md5["ref"]
        row.update({"frames": len(md5["new"]), "verdict": "IDENTICAL" if same else "DIFFERENT",
                    "firstDifferentFrame": next((i for i, (a, b) in enumerate(zip(md5["ref"], md5["new"])) if a != b),
                                                None)})
        ok = ok and same and row["exitRef"] == 0 and row["exitNew"] == 0
        append(args.out, row)
        print(f"{name}: {row['verdict']} ({row['frames']} frames), exits ref {row['exitRef']} new {row['exitNew']}")
    return 0 if ok else 1


# ---- the Ray Tracing Lab: tools/rt_lab.py under this runner's rules (ADR-2257 owns the lab; agreed with hybrid RT) ----
#
# rt_lab.py owns the arms (traced, raster, hybrid) and every assertion; this wraps a run of it in what every lab run gets
# -- the header with the lock holder, the ancestor-lock check (its raster/hybrid arms are GPU work; `--held` tells it
# the lock is ours, since tools/gpu-lock.sh is not re-entrant), the load either side (the traced arm's seconds are CPU
# timings) -- and folds each case's result.json into a row. rt_lab's own exit code is the verdict: 0 only when every
# check passed.
RT_PATHS_EXCLUDED = {12: "a camera dolly: the case's subject is BVH reuse, not one frame",
                     13: "sample counts only"}
RT_PLAY_FROM_ZERO = {14}  # particles: a seek and a play differ by design


def cmd_rt(args):
    require_lock(args)
    os.makedirs(args.out, exist_ok=True)
    hdr = header()
    rt_out = os.path.join(os.path.abspath(args.out), "rt")
    argv = [sys.executable, os.path.join(ROOT, "tools", "rt_lab.py"), "run", "--out", rt_out, "--avgen",
            avgen_binary(args), "--held"]
    if args.cases:
        argv += ["--cases", args.cases]
    if args.arms:
        argv += ["--arms", args.arms]
    load_before = load_average()
    rc, sec = run_avgen(argv, os.path.join(args.out, "rt_lab.log"))
    load_after = load_average()
    load_ok = all(l is not None and l[0] <= args.max_load for l in (load_before, load_after))
    n = 0
    for root, _dirs, files in os.walk(rt_out):
        if "result.json" in files:
            with open(os.path.join(root, "result.json")) as f:
                r = json.load(f)
            append(args.out, {"format": FORMAT, "kind": "rt-case", "case": f"raytracing:{r.get('case')}",
                              "title": r.get("title"), "passed": r.get("passed"), "error": r.get("error"),
                              "checks": r.get("checks"), **hdr, "loadBefore": load_before, "loadAfter": load_after,
                              "timingsValid": load_ok})
            n += 1
    append(args.out, {"format": FORMAT, "kind": "rt-run", "exit": rc, "seconds": sec, "cases": n, **hdr,
                      "loadBefore": load_before, "loadAfter": load_after, "timingsValid": load_ok,
                      "note": None if load_ok else "load above --max-load: rt_lab's timings are not acceptance evidence"})
    print(f"rt_lab: exit {rc} over {n} case(s), {sec} s, load {load_before} -> {load_after}"
          + ("" if load_ok else " (timings not evidence)"))
    return rc


# ---- the Draft view's acceptance numbers (115 Draft addendum section 5.4, A1-A5; Agent 1's ADR-2200 family) -----------
#
# Scaffolded before Draft is on main: every measurement asks the binary whether the interface it needs exists and,
# when it does not, records `available: false` with the reason -- never a number from a path that cannot show it.
#   A1  Neon Dreams, Draft, PARKED, canvas 3600x1914: frame median <= 33 ms, p95 <= 50, GPU median <= 28
#   A2  the same, PLAYING: frame median >= 24 fps (soft)
#   A3  1920x1080, playing: >= 30 fps median
#   A4  Full <-> Draft switch: next frame, no frame over 250 ms after warm-up, no compile on the switch
#   A5  "Render this view" at 1080p, offline, history seek: <= 15 s
# The instrument is Agent 1's Stage A recipe (10-stage-a/01-ui-readiness/measure/batch*.sh), so the numbers are
# comparable with its baseline (GPU median 120.1 ms in Full at 3600x1914, parked): the GUI editor, the canvas set by an
# ImGui layout (tools/labs/draft-layouts/canvas-<size>.ini), `--frames 260 --live-quality emergency --live-target 30
# --parked-clock frozen` (`--play` for the playing arms), `--profile-csv`, rows 60..259 (200 measured after 60).
# The editor writes its preferences, so every run is isolated with AVGEN_PREFS_DIR (ADR-2260) in a scratch folder
# seeded with the layout -- never the owner's -- and the owner's preferences folder is listed (size, mtime, md5)
# before and after to prove it. A binary without AVGEN_PREFS_DIR is refused: it would write the owner's layout.
DRAFT_TARGETS = {"A1": {"frameP50Max": 33.0, "frameP95Max": 50.0, "gpuP50Max": 28.0},
                 "A2": {"fpsMedianMin": 24.0}, "A3": {"fpsMedianMin": 30.0},
                 "A4": {"maxFrameMsAfterSwitch": 250.0, "compilesOnSwitch": 0}, "A5": {"secondsMax": 15.0}}
DRAFT_ARMS = [("A1", "3600x1914", "parked"), ("A2", "3600x1914", "playing"), ("A3", "1920x1080", "playing")]
OWNER_PREFS = os.path.expanduser("~/Library/Application Support/avgen/avgen")


def binary_supports(args, needle):
    """Whether the avgen binary knows `needle`: a flag in --help, or a string compiled into it (an env var)."""
    out = subprocess.run([avgen_binary(args), "--help"], capture_output=True, text=True)
    if needle in (out.stdout + out.stderr):
        return True
    try:
        with open(avgen_binary(args), "rb") as f:
            return needle.encode() in f.read()
    except OSError:
        return False


def api_has_tool(args, tool):
    out = subprocess.run([avgen_binary(args), "call", "capability.list_tools", "{}"], capture_output=True, text=True)
    return tool in out.stdout


def prefs_listing(folder):
    out = {}
    if os.path.isdir(folder):
        for name in sorted(os.listdir(folder)):
            p = os.path.join(folder, name)
            if os.path.isfile(p):
                st_ = os.stat(p)
                with open(p, "rb") as f:
                    out[name] = {"bytes": st_.st_size, "mtime": int(st_.st_mtime), "md5": hashlib.md5(f.read()).hexdigest()}
    return out


def profile_csv_stats(path):
    with open(path) as f:
        rows = list(csv.DictReader(f))[60:260]
    if not rows:
        return None
    def col(r, c):
        try:
            return float(r.get(c) or 0.0)
        except ValueError:
            return 0.0
    fr = [col(r, "frame_ms") for r in rows]
    gpu = [col(r, "gpu.frame ms (GPU)") for r in rows if col(r, "gpu.frame ms (GPU)") > 0]
    p50 = percentile(fr, 0.5)
    return {"frames": len(rows), "frameP50": round(p50, 2), "frameP95": round(percentile(fr, 0.95), 2),
            "gpuP50": round(percentile(gpu, 0.5), 2) if gpu else None,
            "gpuP95": round(percentile(gpu, 0.95), 2) if gpu else None,
            "fpsMedian": round(1000.0 / p50, 2) if p50 else None}


def cmd_draft(args):
    require_lock(args)
    os.makedirs(args.out, exist_ok=True)
    hdr = header()
    rows = []

    def record(row):
        row = {"format": FORMAT, "kind": "draft", **hdr, **row}
        append(args.out, row)
        rows.append(row)
        status = "n/a: " + row["reason"] if row.get("available") is False else \
            ("PASS" if row.get("pass") else ("REF" if row.get("pass") is None else "FAIL")) + " " + \
            json.dumps(row.get("measured", {}))
        print(f"{row['criterion']} {row.get('arm', '')}: {status}")

    has_view = binary_supports(args, "--view")
    has_prefs = binary_supports(args, "AVGEN_PREFS_DIR")
    layouts = os.path.join(ROOT, "tools", "labs", "draft-layouts")
    for criterion, size, state in DRAFT_ARMS:
        for view in ("full", "draft"):
            base = {"criterion": criterion, "arm": f"{view}-{state}", "size": size}
            if not has_prefs:
                record({**base, "available": False,
                        "reason": "this build has no AVGEN_PREFS_DIR (ADR-2260, the UI programme): the editor would "
                                  "write the owner's preferences, so the editor arms are not run"})
                continue
            if view == "draft" and not has_view:
                record({**base, "available": False,
                        "reason": "this build has no --view (the Draft view is on eng/115-draft-renderer, not main)"})
                continue
            tag = f"{criterion}-{view}-{state}-{size}"
            prefs = os.path.join(os.path.abspath(args.out), "prefs-" + tag)
            shutil.rmtree(prefs, ignore_errors=True)
            os.makedirs(prefs)
            shutil.copy(os.path.join(layouts, f"canvas-{size}.ini"), os.path.join(prefs, "editor-layout.ini"))
            argv = [avgen_binary(args), "--project", args.project, "--frames", "260", "--live-quality", "emergency",
                    "--live-target", "30", "--parked-clock", "frozen", "--profile-csv",
                    os.path.join(os.path.abspath(args.out), tag + ".csv")]
            if state == "playing":
                argv += ["--play", "--start-at", f"{args.start:g}"]
            if view == "draft":
                argv += ["--view", "draft"]
            owner_before = prefs_listing(OWNER_PREFS)
            load_before = load_average()
            env = dict(os.environ, AVGEN_PREFS_DIR=prefs)
            start = time.time()
            with open(os.path.join(args.out, tag + ".log"), "w") as log:
                rc = subprocess.run(argv, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT, env=env).returncode
            load_after = load_average()
            owner_after = prefs_listing(OWNER_PREFS)
            load_ok = all(l is not None and l[0] <= args.max_load for l in (load_before, load_after))
            row = {**base, "exit": rc, "seconds": round(time.time() - start, 1), "loadBefore": load_before,
                   "loadAfter": load_after, "loadOk": load_ok, "ownerPrefsUnchanged": owner_before == owner_after,
                   "ownerPrefsBefore": owner_before, "ownerPrefsAfter": owner_after}
            stats = profile_csv_stats(os.path.join(args.out, tag + ".csv")) if rc == 0 else None
            if stats is None:
                record({**row, "available": False, "reason": f"no profile (exit {rc})"})
                continue
            row["measured"] = stats
            t = DRAFT_TARGETS[criterion]
            if view == "full":
                row["pass"] = None  # the reference arm: comparable with Stage A's 120.1 ms baseline (parked, 3600)
            elif criterion == "A1":
                row["pass"] = load_ok and stats["frameP50"] <= t["frameP50Max"] and stats["frameP95"] <= \
                    t["frameP95Max"] and (stats["gpuP50"] or 1e9) <= t["gpuP50Max"]
            else:
                row["pass"] = load_ok and (stats["fpsMedian"] or 0.0) >= t["fpsMedianMin"]
            row["target"] = t
            if not load_ok:
                row["reason"] = "load above --max-load: recorded, not acceptance evidence"
            if not row["ownerPrefsUnchanged"]:
                row["pass"] = False
                row["reason"] = "THE OWNER'S PREFERENCES CHANGED during this run"
            record(row)
    # A4 / A5 need the runtime view switch and the viewport camera input.
    for criterion, tool, what in (("A4", "view.set_mode", "a runtime Full <-> Draft switch"),
                                  ("A5", "view.get_state", "render.capture {camera: viewport}")):
        ok = api_has_tool(args, tool)
        record({"criterion": criterion, "available": False,
                "reason": (f"{what} is not in this build's API (Agent 1, ADR-2206, after API level 3)" if not ok else
                           f"{what} exists but this harness's {criterion} arm is not written yet")})
    failed = [r for r in rows if r.get("available") is not False and r.get("pass") is False]
    return 1 if failed else 0


MIDI_WILDCARD = "MidiInput with a wildcard filter auto-connects sources that appear later"


def exclude_hidden(spec):
    """Every TAG filter excludes hidden cases (coordinator rule, 2026-11-28).

    Catch2 runs a hidden case (`[.]`, `[.perf]`, `[.investigate]`) whenever a filter names one of its tags: Agent 2's
    `[particles]` filter ran the `[.investigate]` particle seek case, which fails by design, and the gate read a false
    exit 42. A comma is OR between test specs and juxtaposition is AND within one, so `~[.]` goes on every alternative:
    `[labs],[crowd]` -> `[labs]~[.],[crowd]~[.]`. A name filter (no `[`) and an empty filter (the full run, which never
    runs hidden cases) are left alone, and an alternative that already says `~[.]` is not doubled."""
    if not spec or "[" not in spec:
        return spec
    return ",".join(part if "~[.]" in part.replace(" ", "") else part + "~[.]" for part in spec.split(","))


def self_test():
    cases = {"[labs]": "[labs]~[.]", "[labs],[crowd]": "[labs]~[.],[crowd]~[.]", "[gpu][headless-paths]":
             "[gpu][headless-paths]~[.]", "[particles]~[.]": "[particles]~[.]", "": "", None: None,
             "a crowd under orders costs*": "a crowd under orders costs*", "~" + "x": "~x",
             "[a]~[.],[b]": "[a]~[.],[b]~[.]"}
    bad = [(k, exclude_hidden(k), v) for k, v in cases.items() if exclude_hidden(k) != v]
    for spec, want in ((None, True), ("", True), ("~MidiInput with a wildcard*", True), ("[labs]~[.]", False),
                       ("~a,~b", True), ("~a,[b]", False)):
        if full_run(spec) != want:
            bad.append(("full_run", spec, want))
    for k, got, want in bad:
        print(f"exclude_hidden({k!r}) = {got!r}, want {want!r}")
    # The Draft harness reads rows 60..259 of a --profile-csv: a warm-up of 60 slow frames must not reach the median.
    import tempfile
    with tempfile.TemporaryDirectory() as d:
        csvp = os.path.join(d, "p.csv")
        with open(csvp, "w") as f:
            f.write("group,frame_ms,gpu.frame ms (GPU)\n")
            for i in range(260):
                f.write(f"0,{500.0 if i < 60 else 40.0},{400.0 if i < 60 else 30.0}\n")
        st_ = profile_csv_stats(csvp)
        if not (st_ and st_["frames"] == 200 and st_["frameP50"] == 40.0 and st_["gpuP50"] == 30.0):
            bad.append(("profile_csv_stats", st_, "200 frames, 40 / 30 ms"))
        with open(os.path.join(d, "x"), "w") as f:
            f.write("a")
        before = prefs_listing(d)
        with open(os.path.join(d, "x"), "w") as f:
            f.write("b")
        if prefs_listing(d) == before:
            bad.append(("prefs_listing", "unchanged", "a changed file must change the listing"))
    print("run.py self-test: " + ("FAILED" if bad else f"{len(cases)} cases passed"))
    return 1 if bad else 0


REFERENCE = os.path.join(ROOT, "tools", "labs", "suite-reference.json")


def skipped_cases(junit_path):
    """(case name, reason) for every skipped case in a Catch2 JUnit report."""
    import xml.etree.ElementTree as ET
    out = []
    try:
        root = ET.parse(junit_path).getroot()
    except (OSError, ET.ParseError):
        return None
    for case in root.iter("testcase"):
        sk = case.find("skipped")
        if sk is not None:
            out.append((case.get("name"), (sk.get("message") or (sk.text or "")).strip()[:300]))
    return out


def full_run(spec):
    """A run the skip reference describes: the whole binary, or the whole binary minus named exclusions."""
    return not spec or all(part.strip().startswith("~") for part in spec.split(","))


def suite_run(args, binary, spec, tag):
    log = os.path.join(args.out, tag + ".log")
    junit = os.path.join(args.out, tag + ".junit.xml")
    spec = exclude_hidden(spec)
    argv = [os.path.join(ROOT, args.bin, "tests", binary)] + ([spec] if spec else []) + \
        ["--reporter", "console", "--reporter", "junit::out=" + junit]
    rc, seconds = run_avgen(argv, log)
    verdict = [m.group(0) for m in grep_log(log, r"^(test cases:.*|All tests passed.*)$")]
    row = {"format": FORMAT, "kind": "suite", "binary": binary, "spec": spec, "exit": rc, "seconds": seconds,
           "verdict": verdict[-1] if verdict else None, **header(), "loadAfter": load_average(), "log": log}
    # The skip count is a result (coordinator gate rule, 2026-11-28): on a full run it must equal the committed
    # reference, and every skip is listed with its reason. More skips than the reference fail the run until explained.
    skips = skipped_cases(junit)
    m = re.search(r"(\d+) skipped", row["verdict"] or "")
    row["skipped"] = int(m.group(1)) if m else 0
    row["skippedCases"] = [{"name": n, "reason": r} for n, r in skips] if skips is not None else \
        {"available": False, "reason": "no JUnit report"}
    if full_run(spec):
        ref = json.load(open(REFERENCE))["skips"].get(binary)
        row["skipReference"] = ref
        if ref is not None and row["skipped"] > ref:
            row["skipExcess"] = row["skipped"] - ref
            row["note"] = f"{row['skipped']} skipped against the reference {ref}: the gate fails until each is explained"
            rc = rc or 3
    # An exit code with no verdict line is a crash; a verdict that disagrees with the exit code is a tooling fault.
    # Neither is a pass (docs/testing.md 11, 18).
    if verdict == [] and rc == 0:
        row["note"] = "exit 0 with no verdict line: not a pass"
    append(args.out, row)
    print(f"{tag}: exit {rc}, {row['verdict']}, {seconds} s, lock {row['gpuLock']}"
          + (f", SKIPS {row['skipped']} > reference {row['skipReference']}" if row.get("skipExcess") else ""))
    if row.get("skipExcess") and isinstance(row["skippedCases"], list):
        for c in row["skippedCases"]:
            print(f"   skipped: {c['name']} -- {c['reason']}")
    return rc


def cmd_suite(args):
    """Both test binaries go through the machine lock, the CPU suite included (coordinator rule, 2026-11-27)."""
    require_lock(args, cpu_suite=True)
    os.makedirs(args.out, exist_ok=True)
    rcs = []
    # The merge gate builds avgen_world_preview with the test binaries: test_rift generates the Rift with it, and without
    # it those cases skip -- an excess skip that looks like a pass (coordinator gate rule, 2026-11-28).
    preview = os.path.join(ROOT, args.bin, "tools", "avgen_world_preview")
    if not os.path.isfile(preview):
        print(f"run.py suite: {preview} is missing; build it with the test binaries "
              f"(cmake --build {args.bin} --target avgen_world_preview)")
        append(args.out, {"format": FORMAT, "kind": "suite", "exit": 4, "note": "avgen_world_preview missing",
                          **header()})
        return 4
    if args.which in ("cpu", "both"):
        if args.midi_protocol:
            # The CoreMIDI wildcard flake protocol: the suite without it, then it alone three times; all must pass.
            rcs.append(suite_run(args, "avgen_tests", "~" + MIDI_WILDCARD, "suite-cpu-excl-midi-wildcard"))
            for r in (1, 2, 3):
                rcs.append(suite_run(args, "avgen_tests", MIDI_WILDCARD, f"midi-wildcard-run{r}"))
        else:
            rcs.append(suite_run(args, "avgen_tests", args.filter, "suite-cpu"))
    if args.which in ("gpu", "both"):
        rcs.append(suite_run(args, "avgen_render_tests", args.filter, "suite-gpu"))
    return 1 if any(rcs) else 0


def cmd_stats(args):
    with open(args.results) as f:
        doc = json.load(f)
    rows = [r for r in doc["rows"] if r.get("kind") in ("bench", "noise")]
    for r in rows:
        print(f"{r['arm']:24} {r['rep']:6} exit {r['exit']} gpu p50 {r.get('gpuP50')} p95 {r.get('gpuP95')} "
              f"compiles {r.get('compilesInWindow')} unwritten {r.get('unwrittenSlots')}")
    return 0


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--bin", default="build/release", help="the build directory (default build/release)")
    sub = p.add_subparsers(dest="command", required=True)
    c = sub.add_parser("cases", help="render lab cases and hash them")
    c.add_argument("lab")
    c.add_argument("--cases", default="all", help="e.g. 1-6 or 301,302 (default all)")
    c.add_argument("--camera", help="override every case's camera with this named camera")
    c.add_argument("--out", required=True)
    c.set_defaults(func=cmd_cases)
    for name, func in (("bench", cmd_bench), ("noise", cmd_noise)):
        b = sub.add_parser(name, help="interleaved headless GPU benchmark" if name == "bench" else "noise floors")
        b.add_argument("specs", nargs="+", help="name=<project or composition path, or lab:case>[@start seconds]")
        b.add_argument("--reps", type=int, default=3)
        b.add_argument("--warmup-frames", type=int, default=60)
        b.add_argument("--frames", type=int, default=200)
        b.add_argument("--fps", type=float, default=30.0)
        b.add_argument("--size", default="1920x1080")
        b.add_argument("--quality", default="ultra")
        b.add_argument("--start", type=float, help="piece time to measure from (default: the case's time, else 0)")
        b.add_argument("--camera", help="a named camera for every arm")
        b.add_argument("--max-load", type=float, default=8.0,
                       help="a rep with the 1-minute load above this, before or after it, is invalid (default 8)")
        b.add_argument("--out", required=True)
        b.set_defaults(func=func)
    t = sub.add_parser("suite", help="run avgen_tests and/or avgen_render_tests under the lock, exit codes recorded")
    t.add_argument("which", choices=["cpu", "gpu", "both"])
    t.add_argument("--midi-protocol", action="store_true", help="CPU: the CoreMIDI wildcard flake protocol")
    t.add_argument("--filter", help="a Catch2 spec (tags are safer than names: a comma splits a name)")
    t.add_argument("--out", required=True)
    t.set_defaults(func=cmd_suite)
    pa = sub.add_parser("paths", help="one lab case through every public headless path (ADR-2233)")
    pa.add_argument("case", help="<lab>:<number>")
    pa.add_argument("--out", required=True)
    pa.set_defaults(func=cmd_paths)
    g = sub.add_parser("gate", help="set R film md5s, main (--ref) against this build (the Stage C merge gate)")
    g.add_argument("--ref", required=True, help="main's avgen binary")
    g.add_argument("--require-all", action="store_true", help="an absent generated scene fails the gate")
    g.add_argument("--out", required=True)
    g.set_defaults(func=cmd_gate)
    rt = sub.add_parser("rt", help="the Ray Tracing Lab through tools/rt_lab.py, under this runner's rules")
    rt.add_argument("--cases", default="", help="rt_lab's --cases (e.g. 1,2,16)")
    rt.add_argument("--arms", default="", help="rt_lab's --arms (traced,raster,hybrid)")
    rt.add_argument("--max-load", type=float, default=8.0)
    rt.add_argument("--out", required=True)
    rt.set_defaults(func=cmd_rt)
    dr = sub.add_parser("draft", help="the Draft view's acceptance numbers A1-A5 (scaffold; see DRAFT_TARGETS)")
    dr.add_argument("--project", default=ND_PROJECT)
    dr.add_argument("--start", type=float, default=45.0)
    dr.add_argument("--quality", default="ultra")
    dr.add_argument("--max-load", type=float, default=8.0)
    dr.add_argument("--out", required=True)
    dr.set_defaults(func=cmd_draft)
    s = sub.add_parser("stats", help="re-read a results.json")
    s.add_argument("results")
    s.set_defaults(func=cmd_stats)
    if argv is None:
        argv = sys.argv[1:]
    if "--self-test" in argv:  # the pure helpers, for tests/unit/test_lab_runner.cpp
        return self_test()
    if "--print-set-r-noise" in argv:  # the noise-floor set, for a shell
        print(" ".join(SET_R_NOISE))
        return 0
    args = p.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
