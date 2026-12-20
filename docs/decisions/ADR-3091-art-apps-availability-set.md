# ADR-3091: The art agent's applications as one availability set

Status: accepted

## Context

The art lane (ADR-2419) drove one application, Blender, and everything downstream asked one question: is the lane on?
`agentRoles(bool blender, ...)` chose the art agent's text, `ArtLane::offers` the tools, Settings one warning line. The
owner's decisions of 2026-12-19 add Houdini (ADR-3092) and Substance 3D Designer and Painter (their own plans). The art
agent must choose among whichever of these can run, without the person naming one, and every place that describes the
agent must agree on which those are.

Painter needs a window of its own, its GPU outside shows, and localhost ports for its licence helper; Houdini needs no
window, no GPU and one licence port (hserver, 1714). The shape has to say so per application.

## Decision

`ai/art_apps.hpp`:

- `AppStatus {app, title, available, reason, installed, version, window (None | StudioOwned), needsGpu, licencePorts,
  capabilities}`. `capabilities` is what this installation and licence can do (Houdini: the licence, whether glTF may be
  exported); the agent's routing reads it.
- `ArtApps {apps}`: `find`, `available(app)`, `any()`. `artAppTitle(app)` is the name a person knows.

`ArtLaneStatus` carries `apps` (Blender first). `available` means any application can run; `reason` stays Blender's.

Made from the one set, so they cannot disagree:

- `agentRoles(const ArtApps&, plan, studioSkills)` replaces `agentRoles(bool, ...)`. The art text names only the
  applications that can run; with more than one it tells the agent to choose by the job.
- `studioSkillsFor(role, apps)`: the engine agent preloads scene-authoring and art-handoff; the art agent also the
  chooser skill `art-apps` when any application can run, and an application's own skill when that one can.
- `ArtToolSpec::app` names each tool's application; `ArtLane::offers` offers a tool only while its application can run.
  `launchesBlender` became `launchesApp`; the show cut-off and its messages name the tool's application.
- Settings > Claude > Agents shows, per application, why it cannot run (Blender always; another only once installed),
  and which ones the art agent can run.

The art sandbox (`ArtSandbox`) gains what an application may need, each off unless a lane asks: `localTcpPorts` (only
those localhost ports, for a licence service), `denyGpu` (IOKit), `neverOpen` (further folders no rule can open, such as
an application's own preferences). A port outside 1..65535 and a never-open folder overlapping the art or scratch folder
are refused.

The shared conventions every application writes by are in the `art-apps` skill: `art/src/<app>/` sources,
`art/work/<asset>/` hand-offs with `handoff.json`, `art/out/<asset>.glb` the only thing `asset.import` takes,
`art/preview/` small previews, and the texture map names.

No compatibility shim: every caller of `agentRoles(bool, ...)` moved to the set.

## Proof

`tests/integration/test_art_apps.cpp`: the set and its JSON; the role, skills and text with none, one and two
applications; the profile's port, GPU and never-open rules and refusals; and against the real sandbox, a connect to a
listening port the profile does not name is refused while the named one connects (and is refused once the port is
removed), and a never-open folder inside a readable root stays shut.

## Consequences

A new application adds an `AppStatus` to `ArtLane::status()`, its tools to `artToolSpecs()` with its `app`, its role
lines, and its skill to the plugin. A window (`StudioOwned`) is declared by the application; opening and closing it is
that lane's work.

## Amendment (2026-12-19): every asset keeps its editable source

The owner asked that every application's editable source be kept, apart from the engine-ready files. Studio does it,
not the agent's script:

- `blender.run` takes `asset`. After a run that finished, Studio's epilogue (appended after the agent's script, so it
  never runs after a failure) packs the textures and saves a copy of the scene into the lane's scratch folder; Studio
  then keeps it as `art/src/blender/<asset>.blend`, which reopens on its own.
- `houdini.run` takes `asset` (it replaces the optional `saveAs`). After a run that finished, the runner saves the scene
  in the extension the running licence writes (Apprentice and Education `.hipnc`, Indie `.hiplc`, otherwise `.hip`) into
  the job folder, and Studio keeps the script as `art/src/houdini/<asset>.py`, the source of truth, and the scene
  beside it.
- Without `asset`, the asset is named by the first GLB the run wrote into `art/out`, else by the `art/work/<asset>/`
  folder it wrote into. A run that made no asset, failed or was cut off keeps nothing. A name other than letters,
  digits, `-` and `_` (at most 64) is refused before anything starts. The result's `source` names what was kept.
- The `art-apps` skill lists each application's source file (Designer `.sbs` or `.recipe.json` for a bundled library
  material, never a copy of the library `.sbsar`; Painter `.spp`; Sampler `.ssa` with its input photos), keeps sources
  out of `art/out` and `art/materials`, and keeps web images in `references/web/`. The art role and the final report
  name both the source and the engine-ready file.

`project.save_as` into another folder now copies all of `art/` and `references/` (copies, never links: a link inside
them, or a folder that is itself a link, is not carried).

`ArtSandbox` gains `neverOpenPrefixes`: name prefixes (an absolute folder plus the start of a file name, such as
`~/Library/Preferences/com.adobe.`) no rule can open, for loose files an application keeps beside others'. A prefix
must be absolute and must not cover the scratch folder.

Proof: `test_art_lane.cpp` (a fake Blender run keeps `<asset>.blend`, named or from its GLB; a run with no asset or a
failed run keeps nothing; `../x` is refused), `test_houdini_lane.cpp` (the fake hython keeps `.py` and `.hipnc` on
Apprentice, `.hiplc` on Indie, the name from `art/work/<asset>/`), `test_self_contained.cpp` (Save As carries `art/`
and `references/`, not a link), `test_art_apps.cpp` (a prefix stays shut under the real sandbox), and the Studio E2E
art chain checks `art/src/houdini/e2e_rocks.py`, `.hipnc` and `art/src/blender/e2e_rocks.blend`. Each failed before the
change.

## Amendment (2026-12-20): preference saves are closed too

A probe on 2026-12-19 showed a gap: Painter, run under a profile that refused every file write outside its scratch
folder, still changed its own plist in `~/Library/Preferences`. An application saves preferences through the
`cfprefsd` daemon over Mach IPC; the daemon writes the plist, so no file rule of the run's covers it.

Measured before choosing (mtime and size of every file in `~/Library/Preferences`, never the contents):

- A small program saving one value under today's art sandbox wrote `~/Library/Preferences/<domain>.plist`.
- With `HOME` and `CFFIXED_USER_HOME` both pointed at a scratch home, it still wrote the real one: the daemon writes
  the account's home, whatever the run's environment says. A scratch home is not a fix.
- With `mach-lookup` of `com.apple.cfprefsd.daemon` and `com.apple.cfprefsd.agent` denied, the save fails
  (`CFPreferencesAppSynchronize` returns false), nothing is written, and the program runs on with the value in memory.
- Designer's `sbsrender`, `sbscooker` and `substance3d_baker`, and Blender 5.2.1 in the background exporting a GLB,
  wrote no preference under either profile, and each ran and produced its files with the daemon closed.

So the shared profile denies those two Mach services, beside the Security server's. Every lane gets it; an application
that cannot start without saving preferences is a finding for its own lane, never an opening in this one. Painter is
the first to try (its probe is still to run, with the owner present).

Proof: `test_art_apps.cpp` runs a program that saves a preference: outside the sandbox (the control) the plist appears;
under the art sandbox the save fails and no plist appears in the real `~/Library/Preferences`. It failed before the
change (the sandboxed save succeeded and wrote the file). `test_art_lane.cpp` checks the rule sits after the never-open
block with no Mach allow after it. The hidden real cases (`[.blender]`, `[.houdini]`, `[.substance-designer]`) pass
under the new profile.

## Amendment (2026-12-20): the prelude imports bpy, bmesh and mathutils

The owner's real Studio run failed with `name 'bpy' is not defined`. blender-mcp's CLI path runs the code with
`exec(code, {'result': {}})`, nothing pre-imported, while the live addon's namespace has `bpy`; a script that assumed it
failed and cost the agent a retry. The prelude Studio prepends to every `blender.run` (`artPrelude`) now starts with
`import bpy, bmesh, mathutils` and `from mathutils import Vector, Matrix, Euler, Quaternion` (all three import in
background Blender; the prelude's own names are all `_avgen_` or `AVGEN_`, so no agent name is shadowed).

The tool description does not quote a prelude length: the prelude also carries the rigged-model helpers and grows
with them, and blender-mcp's CLI path returns only the exception's message, not a traceback, so a line number rarely
reaches the agent. Studio's other fixed Blender scripts (the `--python-expr` factory-settings reset, the GLB to OBJ
conversion, the source epilogue) carry their own `import bpy` and are untouched.

Proof: `test_art_lane.cpp` checks the prelude's imports come first; the fake
blender-mcp now has a `usebpy` step that fails with the real message unless the prelude imported `bpy`, as the CLI
namespace would. A hidden `[.blender]` case runs a script using `bpy`, `bmesh` and `mathutils` with no import in real
Blender. The first two failed before the change.
