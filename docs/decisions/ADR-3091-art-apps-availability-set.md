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
