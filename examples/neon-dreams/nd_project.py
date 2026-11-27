"""Neon Dreams as a real project (115 Stage B, decision D4): what build.py generates and what a person or agent authors.

`build.py --project DIR` writes the film into a project folder that can live outside the repository (the commercial
cast and the owner's audio stay where they are and are referenced by relative path; nothing is copied). Studio and
agents then edit that project. Regenerating must not throw their edits away, so the generator records what it wrote
in `<name>.generated.json` beside the project, and the next run merges three ways:

- **The scene file is the generator's.** If it changed since the last generation (Studio saved over it), the run
  stops: authored edits belong in the project, which overrides the scene. `--force` regenerates over it anyway.
- **The project is merged.** Starting from the new generated document:
  - a top-level key the generator does not write (`editor`, `live`, ...) is kept as authored;
  - a `parameters` entry is kept when the generator never wrote it, or the author changed the generated value;
  - a route, timeline track, cue or timeline source that the last generation did not write is authored and kept.
    It replaces a generated one with the same identity (a route's source, target and component; a track's target
    and component; a source's name), so an edited generated route is the author's from then on;
  - everything else is regenerated.
- **Without a record** (an existing project the generator did not write, or one written before this file existed)
  the run stops rather than guess; `--force` adopts the folder (overwrites, then records).

The default `build.py` run (scene/ in the repository) is unchanged: it overwrites and records nothing.
"""
from __future__ import annotations

import hashlib
import json
import os

RECORD_VERSION = 1


class Refused(Exception):
    """A regeneration that would lose authored work; the message says what and how to proceed."""


def _h(obj):
    return hashlib.sha1(json.dumps(obj, sort_keys=True, separators=(",", ":")).encode()).hexdigest()


def file_md5(path):
    h = hashlib.md5()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def route_id(r):
    return (r.get("source"), r.get("target"), r.get("component", -1))


def track_id(t):
    return (t.get("target"), t.get("component", -1))


def cue_id(c):
    return _h(c)


def source_id(s):
    return s.get("name")


def _items(doc, path):
    cur = doc
    for k in path:
        if not isinstance(cur, dict) or k not in cur:
            return []
        cur = cur[k]
    return cur if isinstance(cur, list) else []


LISTS = {   # name -> (path in the project, identity)
    "routes": (("routes",), route_id),
    "tracks": (("timeline", "tracks"), track_id),
    "cues": (("timeline", "cues"), cue_id),
    "sources": (("sources",), source_id),
}


def record_of(project, scene_md5, generator):
    """What a generation wrote, compact enough to keep beside the project (hashes, not copies)."""
    rec = {"version": RECORD_VERSION, "generator": generator, "sceneMd5": scene_md5,
           "topLevel": sorted(project.keys()),
           "parameters": {k: _h(v) for k, v in project.get("parameters", {}).items()}}
    for name, (path, _) in LISTS.items():
        rec[name] = sorted({_h(x) for x in _items(project, path)})
    return rec


def merge(generated, current, record):
    """The project to write: `generated` with the author's layer of `current` kept (see the module docstring).
    Returns (project, report) where report counts what was kept."""
    out = json.loads(json.dumps(generated))
    kept = {"topLevel": [], "parameters": [], "routes": 0, "tracks": 0, "cues": 0, "sources": 0, "replaced": 0}
    gen_top = set(record.get("topLevel", [])) | set(generated.keys())
    for k, v in current.items():
        if k not in gen_top:
            out[k] = v
            kept["topLevel"].append(k)
    prev_params = record.get("parameters", {})
    params = out.setdefault("parameters", {})
    for k, v in current.get("parameters", {}).items():
        if k not in prev_params or prev_params[k] != _h(v):
            params[k] = v
            kept["parameters"].append(k)
    for name, (path, ident) in LISTS.items():
        prev = set(record.get(name, []))
        authored = [x for x in _items(current, path) if _h(x) not in prev]
        if not authored:
            continue
        # the list in the output, created if the generated document lacks it
        parent = out
        for k in path[:-1]:
            parent = parent.setdefault(k, {})
        lst = parent.setdefault(path[-1], [])
        ids = {ident(x) for x in authored}
        before = len(lst)
        lst[:] = [x for x in lst if ident(x) not in ids] + authored
        kept["replaced"] += before + len(authored) - len(lst)
        kept[name] = len(authored)
    return out, kept


def record_path(out_dir, name):
    return os.path.join(out_dir, name + ".generated.json")


def load_state(out_dir, name):
    """(current project or None, record or None, scene md5 on disk or None)."""
    proj = os.path.join(out_dir, name + ".json")
    scene = os.path.join(out_dir, name + ".scene.json")
    rec = record_path(out_dir, name)
    current = json.load(open(proj)) if os.path.exists(proj) else None
    record = json.load(open(rec)) if os.path.exists(rec) else None
    scene_md5 = file_md5(scene) if os.path.exists(scene) else None
    return current, record, scene_md5


def check_regenerate(out_dir, name, force):
    """Refuse a regeneration that would lose authored work. Returns (current project, record) to merge with."""
    current, record, scene_md5 = load_state(out_dir, name)
    if current is None and scene_md5 is None:
        return None, None   # a new project
    if record is None:
        if force:
            return None, None
        raise Refused("%s holds a Neon Dreams project this generator has no record of (%s missing). Regenerating "
                      "would overwrite it without knowing what is authored. Pass --force to adopt the folder "
                      "(overwrite it, then record)." % (out_dir, os.path.basename(record_path(out_dir, name))))
    if scene_md5 is not None and scene_md5 != record.get("sceneMd5") and not force:
        raise Refused("%s.scene.json changed since the last generation (md5 %s, recorded %s). The scene is the "
                      "generator's; authored edits belong in the project, which overrides it. Move the edits into "
                      "the project, or pass --force to regenerate over them." % (name, scene_md5, record.get("sceneMd5")))
    return current, record
