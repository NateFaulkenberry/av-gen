# ADR-2680: a refused key names the key it meant

Status: accepted

## Context

The owner, 13 Dec, asked Create for "a basic test scene with a light that casts shadows, some clouds and volumetric light". The orchestrator patched the scene document and was refused five times in a row:

- `/lights/0/castShadow` (the key is `castsShadow`);
- `/environment/clouds`, then `/environment/sky/clouds` (clouds are the top-level `/clouds`);
- `/volumetric` (volumetric light is `/environment/volumetricLight`, plus each light's `volumetric`).

`document.patch` was right to refuse each one (ADR-2157): a key the engine does not read is refused, not dropped. But the refusal only said "the engine does not read this key". The model had nothing to converge on, so it guessed again. That cost the owner usage and showed a stream of errors for a simple request.

## Decision

A `scene.unknownKey` finding now teaches. `api::unknownKeyAdvice` (src/api/patch_guidance.cpp) walks the patched document down the same schema the refusal is decided by, to the object the key was written into. It then adds these fields to the finding, next to `message`:

- `didYouMean`: the keys at that object that are near the unknown one, best first, at most five. A key is near when it is the same but for case, a typo (edit distance up to 1, 2 or 3 as the key gets longer), or a shared stem of at least four letters.
- `elsewhere`: schema pointers where the key, or a near key, is read instead, with `*` for every element of an array. It lists at most three exact matches, then at most three near ones, so a key read in many places still shows its relatives. The index covers the whole schema, and also the keys of the guide table's untyped blocks (ADR-2681).
- `validKeys`: the object's keys, sorted, cut at 40 (`validKeysTruncated`).
- `example`: `{pointer, value}`. This is the object's own guide example, or else the example of the first `elsewhere` block that has one.

The message says the same in one paragraph: "Did you mean 'castsShadow'?", "'clouds' is read at /clouds, not here." It lists the valid keys only when nothing is near, and it names `document.schema` with the object's pointer.

`document.patch` refuses with these findings and `document.validate` reports them. The patch's `recovery` now points at them. Everything is deterministic: sorted sets, fixed limits and no clock. The same refusal twice is the same bytes.

The findings' output schema gains the optional fields `didYouMean`, `elsewhere`, `validKeys`, `validKeysTruncated`, `shape` and `example`.

## Consequences

- The five refusals are still refusals. What changed is that each one now carries its correction: tests/unit/test_patch_guidance.cpp checks each owner case and then applies the suggestion.
- The schema walking helpers (`schemaViews`, `resolveSchemaRef`, `standaloneSchema`) moved from document_tools.cpp to patch_guidance.cpp, so both files use them.
