#!/usr/bin/env python3
"""Fetches the official Beat This! checkpoint, converts it to Core ML and writes models/beat_this/ for the build.

  python3 tools/models/fetch_beat_this.py [--variant final|small] [--precision 16|32] [--out DIR] [--venv DIR]

Beat This! (CPJKU/beat_this) is MIT-licensed, code and weights. The weights are never committed: this script downloads
the official checkpoint, checks its pinned sha256, converts it in a virtual environment OUTSIDE the repository
(default ~/Library/Caches/avgen-models/venv-beat-this; torch and coremltools are never installed system-wide), compiles it
and writes, to a gitignored folder:

  beat_this_model.json   what the model is, its checkpoint hash, and the hash of the compiled folder (checked at every load)
  BeatThis.mlmodelc/     the compiled Core ML model
  LICENSE-beat_this.txt  the project's licence, which travels with a bundled model

The app builds, runs and tests without this folder; the install step bundles it when it is present. Needs macOS (Apple
Silicon), git, and either `uv` or a Python 3.12 on the PATH, and a network connection the first time.
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(HERE))
CODE_URL = "https://github.com/CPJKU/beat_this"
CODE_COMMIT = "b95c8ab0c58c2d9fcfd40508ae8dffbc05ac4f5c"   # v1.1.0
CKPT_BASE = "https://cloud.cp.jku.at/public.php/dav/files/7ik4RrBKTS273gp"
CHECKPOINTS = {
    "final0": {"size": 81058141, "sha256": "8c328b45f59d8dd3dff219253ff6a8d6482be57d0133a29140e2febbf8eb8331"},
    "small0": {"size": 8451101, "sha256": "6074be2c4d490c5f6101fcc374a1ec72ae93456e23bb6019783b849f5dc7d47b"},
}
CHUNK, BORDER = 1500, 6


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def tree_sha256(folder):
    """Matches music::providers::beat_this::treeSha256 in src/music/providers/beat_this_model.cpp."""
    rows = []
    for root, _dirs, files in os.walk(folder):
        for name in files:
            path = os.path.join(root, name)
            rows.append((os.path.relpath(path, folder).replace(os.sep, "/"), path))
    total = hashlib.sha256()
    for rel, path in sorted(rows):
        total.update(("%s\n%d\n%s\n" % (rel, os.path.getsize(path), sha256_file(path))).encode())
    return total.hexdigest()


def run(cmd, **kw):
    print("+", " ".join(cmd), flush=True)
    subprocess.run(cmd, check=True, **kw)


def make_venv(venv):
    py = os.path.join(venv, "bin", "python")
    if os.path.exists(py):
        return py
    # Every package, the ones they pull in included, at one version with its checksum, and only ready-built ones: nothing of
    # theirs runs while installing. Made from requirements-beat-this.txt (the command is at its top).
    reqs = ["--require-hashes", "--only-binary", ":all:", "-r", os.path.join(HERE, "requirements-beat-this.lock")]
    if shutil.which("uv"):
        run(["uv", "venv", "--python", "3.12", venv])
        run(["uv", "pip", "install", "--python", py] + reqs)
        return py
    for name in ("python3.12",):   # the lock file is for 3.12
        found = shutil.which(name)
        if found:
            run([found, "-m", "venv", venv])
            run([py, "-m", "pip", "install"] + reqs)
            return py
    sys.exit("fetch_beat_this: need `uv` or Python 3.12 on the PATH to make the conversion environment")


def download_checkpoint(name, work):
    want = CHECKPOINTS[name]
    dest = os.path.join(work, name + ".ckpt")
    if os.path.exists(dest) and sha256_file(dest) == want["sha256"]:
        return dest
    url = "%s/%s.ckpt" % (CKPT_BASE, name)
    print("downloading", url, flush=True)
    tmp = dest + ".part"
    with urllib.request.urlopen(url) as r, open(tmp, "wb") as f:
        shutil.copyfileobj(r, f)
    got = sha256_file(tmp)
    if got != want["sha256"]:
        os.remove(tmp)
        sys.exit("fetch_beat_this: %s has sha256 %s, expected %s; refusing it" % (name, got, want["sha256"]))
    os.replace(tmp, dest)
    return dest


def fetch_code(work):
    src = os.path.join(work, "beat_this_src")
    if not os.path.isdir(src):
        run(["git", "clone", "--quiet", "--no-checkout", CODE_URL, src])
    run(["git", "-C", src, "checkout", "--quiet", CODE_COMMIT])
    head = subprocess.run(["git", "-C", src, "rev-parse", "HEAD"], capture_output=True, text=True, check=True).stdout.strip()
    if head != CODE_COMMIT:
        sys.exit("fetch_beat_this: the source checked out %s, expected %s" % (head, CODE_COMMIT))
    return src


def shipped_weights():
    """The weights the app accepts, from the header it checks them with."""
    header = open(os.path.join(REPO, "src", "music", "providers", "beat_this_model.hpp")).read()
    return re.search(r'kShippedWeightsSha256 = "([0-9a-f]{64})"', header).group(1)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--variant", choices=["final", "small"], default="final")
    ap.add_argument("--precision", choices=["32", "16"], default="16")
    ap.add_argument("--out", default=os.path.join(REPO, "models", "beat_this"))
    ap.add_argument("--venv", default=os.path.expanduser("~/Library/Caches/avgen-models/venv-beat-this"))
    ap.add_argument("--work", default=os.path.expanduser("~/Library/Caches/avgen-models/beat-this-work"))
    a = ap.parse_args()
    if sys.platform != "darwin":
        sys.exit("fetch_beat_this: Core ML needs macOS")
    if os.path.realpath(a.venv).startswith(os.path.realpath(REPO) + os.sep):
        sys.exit("fetch_beat_this: the conversion environment must live outside the repository")
    name = a.variant + "0"
    os.makedirs(a.work, exist_ok=True)
    py = make_venv(a.venv)
    ckpt = download_checkpoint(name, a.work)
    src = fetch_code(a.work)
    build = os.path.join(a.work, "build-%s-%s" % (name, a.precision))
    shutil.rmtree(build, ignore_errors=True)
    run([py, os.path.join(HERE, "convert_beat_this.py"), "--src", src, "--ckpt", ckpt, "--out", build,
         "--precision", a.precision, "--check"])
    out = a.out
    shutil.rmtree(out, ignore_errors=True)
    os.makedirs(out)
    run(["xcrun", "coremlcompiler", "compile", os.path.join(build, "BeatThis.mlpackage"), out])
    compiled = os.path.join(out, "BeatThis.mlmodelc")
    if not os.path.isdir(compiled):
        sys.exit("fetch_beat_this: coremlcompiler did not write BeatThis.mlmodelc")
    is_shipped = sha256_file(os.path.join(compiled, "weights", "weight.bin")) == shipped_weights()
    if name == "final0" and a.precision == "16" and not is_shipped:
        shutil.rmtree(out)
        sys.exit("fetch_beat_this: the converted weights are not the ones the app accepts; nothing was written")
    if not is_shipped:
        print("note: the app and the package use final0 at 16 bits only; this model is for measurements")
    shutil.copyfile(os.path.join(src, "LICENSE"), os.path.join(out, "LICENSE-beat_this.txt"))
    info = json.load(open(os.path.join(build, "model_info.json")))
    manifest = {
        "format": "avgen-beat-this-model", "version": 1, "variant": name, "precision": a.precision,
        "chunkFrames": CHUNK, "borderFrames": BORDER, "compiledModel": "BeatThis.mlmodelc",
        "modelTreeSha256": tree_sha256(compiled), "checkpointSha256": CHECKPOINTS[name]["sha256"],
        "modelVersion": "beat_this 1.1.0 %s, Core ML float%s" % (name, a.precision),
        "code": "%s @ %s" % (CODE_URL, CODE_COMMIT), "licence": "LICENSE-beat_this.txt",
        "convertedWith": {"torch": info["torch"], "coremltools": info["coremltools"]},
    }
    with open(os.path.join(out, "beat_this_model.json"), "w") as f:
        json.dump(manifest, f, indent=1, sort_keys=True)
        f.write("\n")
    print("wrote", out, "(%s, float%s, %s)" % (name, a.precision, manifest["modelTreeSha256"][:12]))


if __name__ == "__main__":
    main()
