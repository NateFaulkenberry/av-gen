# ADR-3130: Substance 3D Painter on the art lane (phase 3)

Status: accepted

## Context

Texturing one specific model (worn, rusty, painted, dirty, with wear that follows its edges and cavities) is what
Substance 3D Painter does best. The supervised probes on 19 and 20 December 2026 (128-substance, probes/03, report 2)
measured Painter 12.2.1 on this machine:

- Under the art sandbox it cannot start: it needs its own folders, `/private/tmp/boost_interprocess`, its licence (the
  Keychain, Creative Cloud's broker socket) and, by inference, its preferences through cfprefsd. With every opening
  the owner approved short of the preferences service, it still crashed at start-up.
- Unsandboxed and windowed, driven through Adobe's remote scripting (`--enable-remote-scripting`, an HTTP JSON server
  on 127.0.0.1:60041, `POST /run.json {"python": <base64>}`), it works:
  - port up 3 to 4 s; create 1.4 s; bake (7 maps at 1024) 2 to 3.5 s; export (glTF PBR Metal Roughness) 1 to 2 s;
  - the whole job about 17 s; peak 2.6 GB; `--vram-budget` honoured.
- Offscreen crashes even unsandboxed.
- `application.close()` crashes Painter, and a crash leaves a recovery prompt that blocks the next start. Closing the
  project and sending SIGTERM exits cleanly. Painter's `aiserver` child lingers a few seconds after it exits.
- A normal launch updates Painter's plist, its own folders and `~/Library/Application Support/Adobe/.adobestatusnotification`.

The owner decided: Painter runs unsandboxed, as a normal launch does, driven only by Studio's fixed actions. No
agent-written code ever runs inside it.

## Decision

`painter.list_materials` and `painter.texture` (ai/painter_lane) join the art lane as app `painter`.

- **Fixed actions, by construction.**
  - Studio sends one of seven fixed Python scripts per step: ready, create, bake, material, export, save, close.
  - The tool's structured arguments reach a script only as base64 JSON, decoded inside it. Nothing in them can close
    the literal or become code.
  - The tool takes no code argument; its schema allows no unknown keys.
- **Started per call and quit right after.** The remote-scripting port takes Python from any local process while
  Painter runs, so Painter lives only for one job:
  - the command line is `--enable-remote-scripting --disable-version-checking --vram-budget <settings>`;
  - quit is: close the project, SIGTERM, then the process group killed (for `aiserver`). Never `application.close()`.
- **Never answers a dialog.** A port not open within 30 s means Painter is waiting on someone: a recovered project, a
  licence or an update. The group is killed and the call reports "Painter didn't become ready" with what the person
  should do.
- **One at a time; never the person's.** A second call is refused while one runs. Painter does not start when a
  process outside the lane runs Painter's executable, or when anything already listens on the port (Studio's scripts
  go to no one else).
- **Shows and Stop.** The tool is `Never` during a show. A show starting or Stop kills the group, and every file the
  job wrote under `art/` is removed.
- **What a job writes.**
  - `art/work/<asset>/maps/<asset>_baseColor.png`, `_orm.png` (Painter's occlusionRoughnessMetallic) and
    `_normal.png` (OpenGL, the project's normal format), plus `handoff.json`;
  - with several texture sets, `<asset>_<set>_<map>.png` grouped by set in `maps`;
  - the source `art/src/painter/<asset>.spp`.
  
  Smart materials and fills come only from Painter's bundled library, checked by name on disk before Painter starts.
- **Meshes.** Painter takes OBJ or FBX. For a GLB, the art lane first runs Studio's own fixed Blender script
  (import glTF, export OBJ) in the art sandbox, writing `art/work/<asset>/<asset>_painter.obj`. Without Blender, a
  GLB is refused with the reason.
- **Status and Settings.**
  - Painter appears in the availability set with `window: StudioOwned` and `needsGpu: true`.
  - Settings > Claude > Agents has a Painter path (empty: /Applications), and `painterVramMb` (default 2048) in the
    settings file.
  - The art role's text, the `painter-authoring` skill and the art-apps chooser: one specific model, Painter when
    offered, else the Designer wear route.

## Consequences

- Painter changes its own preferences and folders when Studio runs it, as it does when the person opens it.
- A window shows for the length of a job.
- Painter's own crash or recovery prompt makes the next job fail cleanly until the person opens Painter once.

## Proof

- `tests/unit/test_painter_lane.cpp`:
  - a hostile argument appears in no script, only its base64;
  - the result path travels as data, and no script calls `application.close`;
  - base64 vectors, the reply parser, the command line, the export names;
  - the tools take no code-like key, and their annotations.
- `tests/integration/test_painter_lane.cpp`, against a stand-in that serves `/run.json` (tests/tools/fake_painter.cpp)
  and leaves a child behind as `aiserver` does:
  - end to end: the steps in order with their arguments, SIGTERM, the maps, handoff and `.spp`, the art folder exactly
    those files;
  - several texture sets;
  - never ready: killed at the deadline;
  - quitting mid-job, a step error, a script error, a cancel mid-export: nothing half-written, no process left;
  - refused before starting: outside the project, not OBJ/FBX, a bad asset name, an unknown material, a `code` key,
    the person's Painter open, the port taken;
  - the library listing;
  - on the art lane: offered, role text and skill, a GLB refused without Blender, off with a reason.
- Hidden `[.substance-painter]`: the real Painter textures a generated sphere with "Copper Worn" at 512, windowed,
  and no Painter or `aiserver` process remains.
