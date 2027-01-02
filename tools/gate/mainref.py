#!/usr/bin/env python3
"""The main reference record (ADR-2390): what main does, measured once per main commit and shared by every gate.

A gate used to rebuild main, re-run main's GPU suite and re-render main's md5 arms to show that a failure or a
difference is not new: 60 to 110 minutes of lock per engine gate. This keeps one record per (full commit hash, build
config) in a cache directory OUTSIDE every worktree:

    ${AVGEN_REF_CACHE:-~/Library/Caches/avgen-ref}/<40-hex commit>/<config>/record.json

The record holds, per part, only what is needed to compare: the known failing GPU/CPU case names and counts, and for
each standard render (tools/gate/ref-renders.json) the md5 of every frame. Frames themselves are never stored, and
nothing under assets/ is copied: the record is a list of names and hashes, local to this machine, never committed.

    mainref.py key         --tree MAIN                 print the record directory (does not create it)
    mainref.py show        --tree MAIN                 print what the record holds
    mainref.py ensure      --tree MAIN --parts gpu,cpu,renders[:liminal,cel]   build the missing parts (UNDER THE LOCK)
    mainref.py compare     --tree MAIN --head HEAD --renders liminal,cel,arl   render HEAD, compare with the record
    mainref.py failures    --tree MAIN --suite gpu|cpu --result RESULT.json    new vs known failures of a head's run
    mainref.py invalidate  --commit SHA | --all | --older-than DAYS | --tree MAIN
    mainref.py list

`ensure` and `compare` run the GPU (renders, the GPU suite, needs-lock cases), so they refuse unless a gpu-lock.sh
process is among their ancestors: wrap the call, `tools/gpu-lock.sh tools/gate/mainref.py ensure ...`, or call it from
inside a gate's hold. Whoever needs a missing part first creates it, in that hold; later gates read it.

A record is a claim about one binary on one machine. Its config key is the build type, the compiler, the AVGEN_* cache
switches, the macOS release, the CPU/GPU model and the entry definitions, so a different build or a different Mac
never reads another's. A render that is not byte-stable (two runs of main differ) is NOT recorded, and the gate falls
back to rendering main itself for that name. See docs/testing.md, "The main reference record", for how to invalidate.
Standard library only.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

SCHEMA = 1
HERE = Path(__file__).resolve().parent
RENDERS_JSON = HERE / "ref-renders.json"


# ---- cache location ---------------------------------------------------------------------------------------------

def cache_root() -> Path:
    root = Path(os.environ.get("AVGEN_REF_CACHE") or Path.home() / "Library" / "Caches" / "avgen-ref").expanduser()
    root = root.resolve()
    # Never inside a checkout: found by walking up for a `.git`, not by running git there (a command aimed at a
    # directory under someone's checkout is exactly what the standing rule forbids).
    for p in [root, *root.parents]:
        if (p / ".git").exists():
            sys.exit(f"mainref: the cache {root} is inside a git checkout ({p}); set AVGEN_REF_CACHE elsewhere")
    return root


def sh(cmd, **kw) -> str:
    return subprocess.run(cmd, capture_output=True, text=True, **kw).stdout.strip()


def full_head(tree: Path) -> str:
    h = sh(["git", "-C", str(tree), "rev-parse", "HEAD"])
    if len(h) != 40:
        sys.exit(f"mainref: {tree} has no HEAD")
    return h


def config_detail(tree: Path, build_dir: str) -> dict:
    cache = tree / build_dir / "CMakeCache.txt"
    if not cache.exists():
        sys.exit(f"mainref: no {cache}; build {build_dir} first")
    entries = {}
    for line in cache.read_text(errors="replace").splitlines():
        if line.startswith(("CMAKE_BUILD_TYPE:", "CMAKE_CXX_COMPILER:", "CMAKE_OSX_DEPLOYMENT_TARGET:")) \
                or line.startswith("AVGEN_"):
            k, _, v = line.partition("=")
            entries[k.split(":")[0]] = v
    cxx = entries.get("CMAKE_CXX_COMPILER", "c++")
    return {
        "build_dir": build_dir,
        "cache": dict(sorted(entries.items())),
        "compiler": sh([cxx, "--version"]).splitlines()[0] if shutil.which(cxx) or os.path.exists(cxx) else "?",
        "macos": platform.mac_ver()[0],
        "machine": platform.machine(),
        "cpu": sh(["sysctl", "-n", "machdep.cpu.brand_string"]),
        "model": sh(["sysctl", "-n", "hw.model"]),
        "renders": hashlib.sha1(RENDERS_JSON.read_bytes()).hexdigest()[:10],
    }


def config_key(detail: dict) -> str:
    h = hashlib.sha1(json.dumps({k: v for k, v in detail.items() if k != "renders"}, sort_keys=True).encode()).hexdigest()[:10]
    return f"{detail['cache'].get('CMAKE_BUILD_TYPE', 'unknown').lower()}-{h}"


def record_dir(tree: Path, build_dir: str) -> Path:
    return cache_root() / full_head(tree) / config_key(config_detail(tree, build_dir))


def load(rd: Path) -> dict:
    f = rd / "record.json"
    if f.exists():
        rec = json.loads(f.read_text())
        if rec.get("schema") == SCHEMA:
            return rec
    return {"schema": SCHEMA, "parts": {}}


def save(rd: Path, rec: dict) -> None:
    rd.mkdir(parents=True, exist_ok=True)
    fd, tmp = tempfile.mkstemp(dir=rd, prefix=".record-")
    with os.fdopen(fd, "w") as fh:
        json.dump(rec, fh, indent=2, sort_keys=True)
    os.replace(tmp, rd / "record.json")      # atomic: a reader sees the old record or the new, never half


# ---- pure comparison helpers (unit-tested) ----------------------------------------------------------------------

def diff_md5(ref: dict, head: dict) -> dict:
    """{'identical': bool, 'different': [names], 'only_ref': [...], 'only_head': [...]} for two {frame: md5} maps."""
    different = sorted(k for k in ref.keys() & head.keys() if ref[k] != head[k])
    only_ref, only_head = sorted(ref.keys() - head.keys()), sorted(head.keys() - ref.keys())
    return {"identical": bool(head) and not (different or only_ref or only_head),
            "different": different, "only_ref": only_ref, "only_head": only_head}


def new_failures(known: list[str], failing: list[str]) -> dict:
    return {"new": sorted(set(failing) - set(known)), "fixed": sorted(set(known) - set(failing)),
            "still": sorted(set(known) & set(failing))}


def entry_def(name: str) -> dict:
    defs = json.loads(RENDERS_JSON.read_text())
    if name not in defs or name.startswith("_"):
        sys.exit(f"mainref: no standard render '{name}' in {RENDERS_JSON.name} (known: "
                 f"{', '.join(k for k in defs if not k.startswith('_'))})")
    return defs[name]


# ---- running ----------------------------------------------------------------------------------------------------

def under_lock() -> bool:
    """A gpu-lock.sh process is among our ancestors."""
    pid = os.getppid()
    for _ in range(40):
        out = sh(["ps", "-o", "ppid=,command=", "-p", str(pid)])
        if not out:
            return False
        ppid, _, cmd = out.partition(" ")
        if "gpu-lock" in cmd:
            return True
        pid = int(ppid.strip() or 0)
        if pid <= 1:
            return False
    return False


def need_lock(what: str) -> None:
    if not under_lock():
        sys.exit(f"mainref: {what} uses the GPU; run it under tools/gpu-lock.sh (a gate's hold)")


def preflight(tree: Path, build_dir: str) -> None:
    r = subprocess.run([str(HERE / "preflight.sh"), "--tree", str(tree), "--build-dir", build_dir, "--no-smoke"])
    if r.returncode:
        sys.exit("mainref: the reference tree is not a clean, built, up-to-date HEAD; no record is taken from it")


def render_frames(tree: Path, name: str, out: Path, build_dir: str) -> tuple[int, dict, float]:
    d = entry_def(name)
    out.mkdir(parents=True, exist_ok=True)
    for f in out.glob("*"):
        f.unlink()
    t0 = time.time()
    log = out.parent / f"{out.name}.log"
    with open(log, "wb") as fh:
        rc = subprocess.run([str(tree / build_dir / "src" / "avgen"), "--headless", "--project", os.path.expandvars(d["project"]),
                             "--render", str(out), "--format", "png", "--range", d["range"], "--size", d["size"],
                             "--fps", str(d["fps"])], cwd=tree, stdout=fh, stderr=subprocess.STDOUT).returncode
    md5 = {p.name: hashlib.md5(p.read_bytes()).hexdigest() for p in sorted(out.glob("*.png"))}
    return rc, md5, time.time() - t0


def ensure_render(tree: Path, name: str, rd: Path, rec: dict, build_dir: str, scratch: Path) -> dict:
    cur = rec["parts"].get("renders", {}).get(name)
    if cur and cur.get("definition") == entry_def(name) and cur.get("stable"):
        return cur
    runs = []
    for i in (1, 2):
        rc, md5, secs = render_frames(tree, name, scratch / f"{name}-{i}", build_dir)
        runs.append((rc, md5, secs))
        print(f"mainref: reference render {name} #{i}: exit {rc}, {len(md5)} frames, {secs:.0f} s", flush=True)
    ok = all(rc == 0 and md5 for rc, md5, _ in runs)
    stable = ok and runs[0][1] == runs[1][1]
    entry = {"definition": entry_def(name), "exit": [r[0] for r in runs], "frames": len(runs[0][1]),
             "stable": stable, "md5": runs[0][1] if stable else {}, "seconds": round(runs[0][2], 1)}
    if not stable:
        print(f"mainref: {name} is NOT recorded ({'a render failed' if not ok else 'two runs of main differ'}); "
              "gates must render main themselves for it", flush=True)
    rec["parts"].setdefault("renders", {})[name] = entry
    save(rd, rec)
    return entry


def run_suite(tree: Path, binary: str, name: str, filt: str, shards: int, out: Path, nice: bool) -> dict:
    cmd = ([ "nice", "-n", "10"] if nice else []) + [
        sys.executable, str(tree / "tools/ci/catch2_run.py"), "run", "--binary", str(tree / binary), "--name", name,
        "--label", name, "--out", str(out), "--shards", str(shards), "--timeout-min", "240",
        "--tmp-base", tempfile.mkdtemp(dir="/tmp", prefix="avts.")]   # SHORT: sun_path is 104 bytes (ADR-2390)
    if filt:
        cmd += ["--filter", filt]
    subprocess.run(cmd, cwd=tree)           # its exit code is its verdict; result.json is what we keep
    f = out / "result.json"
    return json.loads(f.read_text()) if f.exists() else {}


def brief(r: dict) -> dict:
    keys = ("ok", "listed", "ran", "passed", "failed", "skipped", "expected_failures", "failure_names",
            "expected_failure_names", "seconds", "slowest")
    return {k: r.get(k) for k in keys}


def part_key(which: str, filt: str) -> str:
    """'gpu' for the whole suite, 'gpu[<filter>]' for a filtered one: a filtered record answers only its own filter."""
    return f"{which}[{filt}]" if filt else which


def ensure_suite(tree: Path, which: str, rd: Path, rec: dict, build_dir: str, scratch: Path, filt: str = "") -> None:
    key = part_key(which, filt)
    if key in rec["parts"]:
        return
    if which == "gpu":
        r = brief(run_suite(tree, f"{build_dir}/tests/avgen_render_tests", "gpu", filt, 1, scratch / "gpu", False))
    else:
        # The CPU suite as the gate runs it (ADR-2390): the untagged part in shards, the [needs-lock] part alone.
        a = run_suite(tree, f"{build_dir}/tests/avgen_tests", "cpu-unlocked", "~[needs-lock]", 4, scratch / "cpu-a", True)
        b = run_suite(tree, f"{build_dir}/tests/avgen_tests", "cpu-needs-lock", "[needs-lock]~[.]", 1, scratch / "cpu-b", False)
        r = {"ok": bool(a.get("ok") and b.get("ok")), "unlocked": brief(a), "needs_lock": brief(b),
             "failure_names": sorted(set(a.get("failure_names", [])) | set(b.get("failure_names", []))),
             "skipped": (a.get("skipped") or 0) + (b.get("skipped") or 0),
             "expected_failure_names": sorted(set(a.get("expected_failure_names", [])) | set(b.get("expected_failure_names", [])))}
    if not r.get("listed", r.get("unlocked", {}).get("listed")):
        sys.exit(f"mainref: the {which} suite produced no result; nothing recorded")
    r["failure_names"] = r.get("failure_names") or []
    r["filter"] = filt
    rec["parts"][key] = r
    save(rd, rec)
    print(f"mainref: recorded {key}: {len(r['failure_names'])} known failure(s)", flush=True)


# ---- commands ---------------------------------------------------------------------------------------------------

def cmd_key(a) -> int:
    print(record_dir(Path(a.tree).resolve(), a.build_dir))
    return 0


def cmd_show(a) -> int:
    rd = record_dir(Path(a.tree).resolve(), a.build_dir)
    rec = load(rd)
    print(f"{rd}\n  parts: {', '.join(sorted(rec['parts'])) or '(none)'}")
    for n, e in rec["parts"].get("renders", {}).items():
        print(f"  render {n}: {'stable, ' + str(e['frames']) + ' frames' if e.get('stable') else 'NOT RECORDED'}")
    for s, p in sorted(rec["parts"].items()):
        if s.split("[")[0] in ("gpu", "cpu"):
            print(f"  {s}: {len(p['failure_names'])} known failure(s), {p.get('skipped')} skipped")
    return 0


def parse_parts(spec: str) -> tuple[set[str], list[str]]:
    parts, renders = set(), []
    for item in spec.split(";"):
        item = item.strip()
        if item.startswith("renders"):
            parts.add("renders")
            if ":" in item:
                renders += [x for x in item.split(":", 1)[1].split(",") if x]
        elif item:
            parts.update(x for x in item.split(",") if x)
    if "renders" in parts and not renders:
        renders = [k for k in json.loads(RENDERS_JSON.read_text()) if not k.startswith("_")][:3]  # liminal, cel, arl
    return parts, renders


def cmd_ensure(a) -> int:
    tree = Path(a.tree).resolve()
    parts, renders = parse_parts(a.parts)
    need_lock("ensure")
    preflight(tree, a.build_dir)
    rd = record_dir(tree, a.build_dir)
    rec = load(rd)
    if a.refresh:
        for p in parts:
            rec["parts"].pop(part_key(p, a.gpu_filter if p == "gpu" else ""), None)
    rec.update({"commit": full_head(tree), "config": config_detail(tree, a.build_dir), "created": rec.get("created") or time.strftime("%F %T")})
    scratch = Path(tempfile.mkdtemp(prefix="avgen-ref-"))
    try:
        for n in renders:
            ensure_render(tree, n, rd, rec, a.build_dir, scratch)
        for s in ("gpu", "cpu"):
            if s in parts:
                ensure_suite(tree, s, rd, rec, a.build_dir, scratch, a.gpu_filter if s == "gpu" else "")
    finally:
        shutil.rmtree(scratch, ignore_errors=True)       # frames are never kept
    return cmd_show(a)


def cmd_compare(a) -> int:
    tree, head = Path(a.tree).resolve(), Path(a.head).resolve()
    names = [n for n in a.renders.split(",") if n]
    need_lock("compare")
    rd = record_dir(tree, a.build_dir)
    rec = load(rd)
    missing = [n for n in names if not (rec["parts"].get("renders", {}).get(n) or {}).get("stable")
               or rec["parts"]["renders"][n].get("definition") != entry_def(n)]
    scratch = Path(tempfile.mkdtemp(prefix="avgen-ref-"))
    status = 0
    try:
        for n in missing:
            print(f"mainref: no usable record of {n} for {rd.parent.name[:12]}; taking it now (this hold)", flush=True)
        if missing:
            preflight(tree, a.build_dir)
            rec.update({"commit": full_head(tree), "config": config_detail(tree, a.build_dir), "created": rec.get("created") or time.strftime("%F %T")})
            for n in missing:
                ensure_render(tree, n, rd, rec, a.build_dir, scratch)
        for n in names:
            e = rec["parts"]["renders"][n]
            if not e.get("stable"):
                print(f"{n} NO REFERENCE (main is not byte-stable or failed; render main by hand)")
                status = 2
                continue
            rc, md5, secs = render_frames(head, n, scratch / f"{n}-head", a.build_dir)
            d = diff_md5(e["md5"], md5)
            if rc != 0:
                print(f"{n} HEAD RENDER FAILED (exit {rc})")
                status = 1
            elif d["identical"]:
                print(f"{n} IDENTICAL ({len(md5)} frames)")
            else:
                print(f"{n} DIFFERENT ({len(d['different'])} of {len(md5)}; only in main {len(d['only_ref'])}, "
                      f"only in head {len(d['only_head'])}; first {', '.join(d['different'][:3])})")
                status = max(status, 1)
    finally:
        shutil.rmtree(scratch, ignore_errors=True)
    return status


def cmd_failures(a) -> int:
    rec = load(record_dir(Path(a.tree).resolve(), a.build_dir))
    part = rec["parts"].get(part_key(a.suite, a.filter))
    if not part:
        print(f"mainref: no {part_key(a.suite, a.filter)} record for this main commit; run `ensure --parts {a.suite}"
              f"{' --gpu-filter ' + repr(a.filter) if a.filter else ''}` in a hold")
        return 2
    res = json.loads(Path(a.result).read_text())
    d = new_failures(part["failure_names"], res.get("failure_names", []))
    print(f"{a.suite}: {len(d['new'])} new, {len(d['still'])} known and still failing, {len(d['fixed'])} fixed")
    for k in ("new", "still", "fixed"):
        for n in d[k]:
            print(f"  {k}: {n}")
    return 1 if d["new"] else 0


def cmd_invalidate(a) -> int:
    root = cache_root()
    if not root.exists():
        print("nothing cached")
        return 0
    if a.all:
        shutil.rmtree(root)
        print(f"removed {root}")
        return 0
    doomed = []
    if a.commit:
        doomed = [p for p in root.iterdir() if p.name.startswith(a.commit)]
    elif a.tree:
        doomed = [root / full_head(Path(a.tree).resolve())]
    elif a.older_than is not None:
        cutoff = time.time() - a.older_than * 86400
        doomed = [p for p in root.iterdir() if p.stat().st_mtime < cutoff]
    else:
        sys.exit("mainref: invalidate needs --commit, --tree, --older-than or --all")
    for p in doomed:
        if p.exists():
            shutil.rmtree(p)
            print(f"removed {p}")
    return 0


def cmd_list(a) -> int:
    root = cache_root()
    for p in sorted(root.glob("*/*/record.json")) if root.exists() else []:
        print(f"{p.parent.parent.name[:12]} {p.parent.name} {time.strftime('%F %T', time.localtime(p.stat().st_mtime))} "
              f"{', '.join(sorted(load(p.parent)['parts']))}")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    for name, fn in (("key", cmd_key), ("show", cmd_show), ("ensure", cmd_ensure), ("compare", cmd_compare),
                     ("failures", cmd_failures), ("invalidate", cmd_invalidate), ("list", cmd_list)):
        p = sub.add_parser(name)
        p.set_defaults(fn=fn)
        p.add_argument("--tree", default="")
        p.add_argument("--build-dir", default="build/release")
        if name == "ensure":
            p.add_argument("--parts", required=True)
            p.add_argument("--refresh", action="store_true")
            p.add_argument("--gpu-filter", default="", help="record the GPU suite for this Catch2 filter only")
        if name == "compare":
            p.add_argument("--head", required=True)
            p.add_argument("--renders", required=True)
        if name == "failures":
            p.add_argument("--suite", choices=["gpu", "cpu"], required=True)
            p.add_argument("--result", required=True)
            p.add_argument("--filter", default="", help="the GPU filter the head's run used (must match a filtered record)")
        if name == "invalidate":
            p.add_argument("--commit", default="")
            p.add_argument("--all", action="store_true")
            p.add_argument("--older-than", type=float, default=None)
    a = ap.parse_args()
    if a.cmd in ("key", "show", "ensure", "compare", "failures") and not a.tree:
        ap.error("--tree (the main worktree) is required")
    return a.fn(a)


if __name__ == "__main__":
    sys.exit(main())
