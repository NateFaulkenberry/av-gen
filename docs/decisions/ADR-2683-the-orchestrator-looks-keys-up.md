# ADR-2683: the orchestrator looks keys up before it patches

Status: accepted

## Context

The refusals of 13 Dec (ADR-2680) came from the orchestrator's own guesses. Its role text said "Lights ... are driven through parameters, not edited directly". That is true of an existing light, but it left no way to add one, so the model improvised one. The scene-authoring skill said only that "anything the tools do not cover can be a document.patch". Neither text named a scene key. Neither text contained a wrong key name either (castShadow, environment.clouds), so the fix is to add guidance, not to correct a spelling.

## Decision

**The orchestrator's role text** (`kProductKnowledge`, src/ai/context.cpp) now separates two cases. An existing light is driven by its parameters. Adding a light, or anything else the scene lacks, is a structural edit. A new paragraph says:

- Prefer a dedicated tool: parameter.set and environment.set for values, scene.create_node, camera.* and modulation.*. Patch only for structure.
- Never guess a key: call `document.schema` first, starting from its example.
- The three key families guessed wrong on 13 Dec:
  - `castsShadow` on an entry of `lights`;
  - the top-level `clouds` with `lobes` of `{c, r}`;
  - `environment.volumetricLight` with the air of `volumeDensity` and each light's `volumetric`.
- After a refusal, apply its `didYouMean`, `elsewhere` or `example` rather than vary the guess.

**The engine agent's prompt** gets the same rule in one sentence.

**The scene-authoring skill** gets a "Patching the scene document" section. It gives the look-up order (document.get, document.schema, document.patch with an optional dry run), the same key families, and how to read a refusal's finding. No ADR number appears in any model-facing text.

## Consequences

- With the role text, the skill and the teaching refusals together, the owner's request needs at most one correction per block. With the example from `document.schema ""`, it needs none.
