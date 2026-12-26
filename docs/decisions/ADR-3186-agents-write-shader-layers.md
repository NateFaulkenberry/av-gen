# ADR-3186: Agents write shader layers: `shader.check`, `shader.add`, `shader.set`, `shader.remove`, `shader.list`

- Status: Accepted (2026-12-22), eng/shader-layers.
- Code: `src/api/shader_tools.cpp` (the tools), `src/app/engine_shader_block.cpp` (the "shaders" project block),
  `src/shaders/shader_layers.{hpp,cpp}` (named layers, `repath`, `reorder`), the `shader` capability
  (`src/ai/capabilities.cpp`), the engine agent's role line (`src/ai/agent_roles.cpp`), the assistant context
  (`src/ai/context.cpp`).
- Tests: `tests/unit/test_shader_layer_tools.cpp` (`[shader-layer-tool]`), `tests/rendering/test_shader_layer_tool_gpu.cpp`
  (`[gpu][shader-layer-tool]`), the live-policy table (`tests/unit/test_api_live_policy.cpp`).
- Skill: `resources/studio-plugin/skills/shader-layers` (preloaded for the engine agent only).
- Related: ADR-3187 (the safety guard), ADR-3188 (the check job and its preview).

## Context

The engine agent could stylise a scene only through existing parameters (look/*, post/*, grade/*, the environment).
A look those cannot make -- a watercolour bleed, a glow pattern of its own, an effect timed to the music -- was out of
reach, though the engine has had user shader layers since milestone 0.4 (ADR-006, ADR-014): a WGSL file with an
ISF-style header, inputs registered as parameters `shader/<name>/<input>`, Background / Post / Late stages, saved in the
project's `shaders` list and drawn by the offline render. What was missing:

1. No tool reached them. The only ways in were the editor's file picker and a hand-edited project.
2. They were outside the transaction snapshot (`ai/transaction.hpp` said so), so a tool that added one could not be
   undoable.
3. A compile error drew the layer as magenta stripes and logged a line nobody would read; nothing told an author which
   line of its own source was wrong.
4. Nothing stood between agent-written GPU code and the machine (ADR-3187).

## Decision

- **Five tools.** `shader.check {name, source, stage, inputs?, time?, width?, tier?}` checks a layer and previews it
  (ADR-3187, ADR-3188) and changes nothing. `shader.add {check}` adds the layer a *passed* check job checked: a check
  that failed, has not finished, is unknown to the session, or whose staged source has changed since is refused.
  `shader.set {name, enabled?, stage?, position?}`, `shader.remove {name}` and `shader.list {}` complete the set.
  Controls need no tool: inputs are parameters, so `parameter.set`, `modulation.create` and the timeline drive them.
- **The file.** `shader.add` writes the checked bytes to `<project>/shaders/<name>.wgsl`, or `<name>-N.wgsl` when that
  name holds other bytes (a person's file is never overwritten; identical bytes are reused). The name is an identifier
  (letters, digits, `_`, starting with a letter, at most 48), so it cannot carry a path. The shaders folder and the file
  are refused if they are links, the target is held inside the project folder on its canonical form, and it goes through
  `PathPolicy::forWrite`. Each new version is a new file, so an undo can put the old one back by pointing at it.
- **Named layers.** A layer's name was its file's stem. Now a project entry may carry `"name"` (written only when it
  differs from the stem), so the layer `tint` keeps its parameter paths when its source moves to `tint-2.wgsl`.
  `ShaderLayerSet::repath` points a layer at a new file and keeps the values of the inputs that keep their name and
  type (by name, not position).
- **Undo: the "shaders" block.** `Engine::projectBlock("shaders")` is the layer list -- name, path (relative to the
  project), stage, enabled -- plus each layer's input values, because a removed layer's parameters are gone and a
  restore would otherwise bring it back at its defaults. It is a *snapshot-only* block
  (`Engine::snapshotOnlyProjectBlocks`): the transaction snapshot captures it, Studio's edit capture measures it (one
  `ProjectBlocksChange`), `applyProjectBlocks` installs it (before the source rack, as the load does), but
  `document.patch {document: project}` does not write it (it names the shader tools as the owner), so nothing reaches a
  project's layers except through the check. Installing is a sync by name: a layer that stays keeps its parameters and
  the routes on them; one whose file changed is repathed; the rest are added or removed; then the order is applied and
  routes rebind. Every shader edit is therefore one undo step, and a rolled-back transaction also deletes the file it
  created (the compensation log).
- **Live.** `shader.check` is a job and `shader.add` / `shader.set` / `shader.remove` compile or rebuild the post chain,
  so all four are `liveShow: never` (held during a show for any client but the operator); `shader.list` is safe.
- **Agent-facing text** says when to reach for a layer (after the settings), the contract in brief, and three generic
  examples (a colour bleed, beat rings, feedback trails). The examples are tested: the static guard and a GPU check pass
  each of them.

## Consequences

- An agent can build a look of its own, see it, and add it in one undoable step; the person can undo, toggle, reorder
  or delete it like any other edit, and it saves and reopens with the project.
- The editor's own "add shader layer" path is unchanged: it does not run the check (a person picks a file they trust).
  A file the person edits on disk still hot-reloads without a check.
- Not done: shaders on a model's surfaces, compute shaders, and a layer per camera or per shot. A depth input came with ADR-3330.
