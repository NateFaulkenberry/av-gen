# ADR-3092: Houdini on the art lane

Status: accepted

## Context

The owner's decisions of 2026-12-19 (research and plan in the review folder 127-houdini): Houdini Apprentice is
installed and activated on the machine; Indie will not be bought. The art agent gets Houdini for procedural work beside
Blender, chosen by the agent, never by the person naming an application (ADR-3091). On Apprentice, glTF, FBX and Alembic
export are not allowed by the licence; OBJ export is. The owner accepted the route: OBJ out of Houdini, the GLB made in
Blender, never a Python exporter written to get round the licence.

Probes on this machine (Houdini 22.0, Apple silicon), all under a sandbox profile:

- `hython` asks the local licence server, hserver, on localhost:1714. With only that port open, `hou.licenseCategory()`
  reports Apprentice. With no network at all it finds no licence (exit 3, "No licenses could be found").
- With IOKit denied (no GPU), hython, SOP cooks, OBJ export and a Karma CPU render all work. OpenCL nodes fail: there is
  no CPU OpenCL device on macOS.
- The Karma ROP starts husk through `/bin/sh`, which runs `/bin/bash`, by name on PATH. When that exec is denied, hython
  does not fail: it hangs. The lane's timeout is therefore part of the design, not a nicety.
- `HOUDINI_USER_PREF_DIR` (with `__HVER__`), `HOUDINI_NO_ENV_FILE` and `HOUDINI_TEMP_DIR` keep every file Houdini writes
  in a folder Studio owns. `HOUDINI_NOHKEY` stops a failed licence check from opening the License Administrator.
- The installation's help is in plain-text zips (`<Resources>/houdini/help/{hom,nodes,vex,io}.zip`).

## Decision

`ai/houdini_lane.{hpp,cpp}`, owned by the art lane (`ArtLane::houdini()`); tools `houdini.run`, `houdini.search_docs`
and `houdini.read_doc`, the art agent's only.

- **No third-party server.** Studio writes a short Python runner into the lane's scratch folder and runs
  `hython runner.py request.json` once per call, in a process group of its own, under the art sandbox:
  writes only `art/` and the scratch folder, reads nothing else of the home folder, execs only hython, hython3.13 and husk
  from the installation and `/bin/sh` and `/bin/bash`, localhost:1714 the only reachable port, IOKit denied, signals only
  to its own processes (ADR-3090), `~/Library/Preferences/houdini` and `/tmp/houdini_temp` never opened. The environment
  is built from nothing (`houdiniEnvironment`): HOME, TMPDIR, preferences and temporary files in the scratch folder.
- **Time.** 5 minutes by default, at most 15 (`timeoutSeconds`); then the group is killed. A show cuts a run off as it
  does Blender's (`launchesApp`), and Stop kills it.
- **The licence.** A short probe run at each configuration reads the licence category and version; every run's result
  carries them again. Capabilities: `licence`, `gltfExport` (false on Apprentice and when unknown), `objExport`,
  `watermarkedRenders`. "No licenses could be found" turns Houdini's half of the lane off with a reason; the lane never
  opens a login or a licence dialog.
- **The runner's helpers.** `avgen_export_obj(node, asset)` writes `art/work/<asset>/<asset>.obj` and `handoff.json`;
  `avgen_export_glb` refuses unless the licence allows glTF; `avgen_preview` renders a Karma CPU preview (1024 px by default, at most 1280; 384 and 512 at first) into
  `art/preview/<asset>_houdini.png`. `saveAs` keeps the script as `art/src/houdini/<name>.py`, the asset's source.
- **The docs.** `houdini.search_docs` and `houdini.read_doc` read the installation's help zips with the system libarchive
  (as ADR-3088): no Houdini process, no licence, no network.
- **Routing.** The art role's text says what this licence allows: on Apprentice, OBJ from Houdini, the GLB made by
  `blender.run`, then `asset.import`. Without Blender, an Apprentice Houdini cannot hand over a model, and the text says so.
  The `houdini-authoring` skill (helpers, recipes, traps) is preloaded only when Houdini can run.
- **Finding it.** Settings' `agents.houdini` (a hython path), else the Launcher's default
  `/Applications/Houdini/Current/.../bin/hython`. Studio never installs or licenses Houdini. Settings shows Houdini's
  reason only once it is installed.

## Proof

`tests/integration/test_houdini_lane.cpp`, with the stand-in hython (`tests/tools/fake_blender_mcp.cpp`, built as
`fake-houdini/bin/hython`): the table and status; the role's routing; the environment; a run's produced files, saveAs, a
refused .hip and name, a timeout and a cancel; an unlicensed install; NEGATIVE against the real sandbox (~/.claude, the
person's Houdini preferences, the home folder, a port other than 1714, the GPU, an outside process, any other program);
the docs over test zips. End to end with the fake `claude`: Houdini OBJ, Blender GLB, the import; a show cutting a
Houdini run off. Studio E2E `art_houdini_chain`: a typed request in the real window takes the same route and the model
lands in the scene. Hidden `[.houdini]` (AVGEN_TEST_HYTHON, run under tools/gpu-lock.sh): the real Apprentice install
under the sandbox.

## Consequences

The GLB from an Apprentice Houdini always passes through Blender, so a Houdini asset needs both applications. Karma
previews on Apprentice carry a watermark; they are check images, never imported. OpenCL nodes (heightfield erosion,
Vellum and Pyro on the GPU) are out of reach on this Mac; the skill says which CPU nodes to use instead.
