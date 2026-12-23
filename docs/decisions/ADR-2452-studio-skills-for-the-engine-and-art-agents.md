# ADR-2452: Studio's skills for the engine and art agents (C2 Piece 7)

- Status: Accepted (2026-12-10), eng/c2-piece7-skills
- Code: `resources/studio-plugin/` (the plugin: `.claude-plugin/plugin.json`, `skills/scene-authoring/SKILL.md`,
  `skills/art-handoff/SKILL.md`), `src/ai/studio_plugin.{hpp,cpp}` (finding the folder, the skill names),
  `src/ai/agent_roles.{hpp,cpp}` (`AgentRole::skills`, the `skills` key of agents.json), `src/ai/claude_session.{hpp,cpp}`
  (`pluginDir`, `--plugin-dir`), `src/ai/control_plane.{hpp,cpp}` (`setStudioPluginDir`), `src/app/application.cpp`
- Tests: `tests/unit/test_studio_plugin.cpp`, `tests/integration/test_claude_delegation.cpp` (the A/B on the fake),
  `tests/tools/fake_claude.cpp` (loads a plugin as Claude Code does), the hidden `[.claude-cli]` case in
  `tests/integration/test_claude_cli_contract.cpp` with `tests/tools/claude_agents_probe.py`
- Builds on: ADR-2413 (roles and delegation), ADR-2419 (the art lane and its conventions), ADR-2420, ADR-2450, ADR-2451, the
  C2 plan (`26-plan-c2-multi-agent`, Piece 7)

## Context

The engine agent and the art agent start with a short role text and the tool catalogue. What they lack is the two things a
person briefing a colleague would hand over first: how a scene is built through the tools, and what a model must look like for
the engine to take it. Both exist as documents (`docs/api/tools.md`, `docs/authoring.md`, `docs/api/gltf-export.md`), but a
subagent reads no repository, and the app is not run from one.

## Decision

1. **A plugin, tracked in the repository.** `resources/studio-plugin/` is a Claude Code plugin named `avgen-studio` with two
   skills. `scene-authoring` condenses the authoring pages and the tool catalogue: look before writing, never guess a parameter
   path, build with `asset.import` and `scene.create_node`, route audio to a few ideas, check with `render.capture`, and what
   not to do. It names tools and points at the generated catalogue; it restates no range or schema. `art-handoff` is the
   convention sheet and follows `docs/api/gltf-export.md` and the art lane's prelude: a GLB in `art/out`, Y-up and metres, one
   root node per GLB, triangles with outward normals, plain unique material names, emission through a non-zero
   `emissiveFactor` and `KHR_materials_emissive_strength`, small CPU previews, and the handoff steps.
2. **What the importer does and does not read.** The sheet was checked against the loader and the art code. Names are
   addresses (node names become entity names, material names are kept and addressable); the engine does not read a name to
   decide that something glows, so "emissive part naming" is a Studio convention (a `_emit` suffix, one emitter per material,
   said in the closing paragraph) and the sheet says plainly that the glow itself comes from the material's factor.
3. **Preloaded on two agents.** The generated agents.json gives the engine and art definitions a `skills` array
   (`avgen-studio:scene-authoring`, `avgen-studio:art-handoff`), which Claude Code injects into the agent's context at start.
   The orchestrator does not preload them: it delegates, and an agent carries what it needs. A role switched off in Settings
   leaves the other with its skills. With no plugin found the definitions carry no `skills` key.
4. **Loaded with `--plugin-dir`, only with delegation.** The launch adds `--plugin-dir <folder>` when the config has delegated
   roles and a folder was resolved. With agents off the launch is exactly as before. `--setting-sources user` and
   `--strict-mcp-config` are unchanged: the plugin adds skills, not servers, hooks or settings.
5. **No user path in a tracked file.** The folder is resolved at run time from the executable: beside it
   (`studio-plugin`), in an app bundle (`../Resources/studio-plugin`), in an install tree (`../share/avgen/studio-plugin`), and,
   in a development build only, the source tree. A candidate counts only when it holds `plugin.json` and both skills'
   `SKILL.md`. Not finding it is not an error. A test scans every tracked file of the plugin for a user path, an address and an
   ADR number.
6. **The fake and the contract.** The fake `claude` reads `--plugin-dir` as Claude Code does, lists the skills in its init
   message and logs what each delegated agent preloaded; an agent naming a skill the plugin lacks is refused there. The A/B
   test runs one script without and with the plugin: same outcome and calls, and the argv differs only by `--plugin-dir`.
   The hidden `[.claude-cli]` case, run on the real `claude` against the local stand-in API, shows the skills reach the
   agents: the stand-in records whether each agent's request carries each skill's marker line.

## Amendment (2026-12-23): the orchestrator may read the audio-analysis skill

Point 3 says the orchestrator preloads no skill. That stands: it still preloads none. ADR-3200 added a third skill,
`audio-analysis` (how to investigate a song), which the engine agent preloads. The orchestrator makes creative choices
that depend on the music, so it may Read that one skill's folder: when the plugin is passed with delegation,
the launch allows one Read rule on `skills/audio-analysis/` and the role text says to read it first when a request
depends on how the song behaves (sections, stems, key moments, or a scene, cut or feed choice built on them). A request
that only makes one thing follow one stem or signal does not need it. Claude Code's own Skill tool stays off, because it
would also offer the person's own skills. With no plugin, or with agents off, nothing changes.

The same day a second folder joined it on the same terms: `audio-visual-direction` (what a scene should do about its
music), which the engine agent also preloads and the orchestrator reads before planning a scene's response to its music.

## Not here

Installing the plugin folder into a packaged editor (the package list in `cmake/Install.cmake` covers the engine package
only; a packaged editor is out of scope there). The real-CLI run needs the owner's go; nothing in AV Gen reads or holds a
Claude token.
