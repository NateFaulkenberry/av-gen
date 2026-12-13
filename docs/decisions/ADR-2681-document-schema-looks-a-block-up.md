# ADR-2681: `document.schema` looks a block up

Status: accepted

## Context

No tool answered "what keys does a light, clouds or the environment take?". `document.get` shows only the keys a scene happens to have. `document.validate` judges a document the caller has already written. The scene schema (schemas/avgen-scene.schema.json) is a file the model in Create cannot read. So the model wrote keys from memory and learned them from refusals (ADR-2680).

## Decision

**A new read-only tool, `document.schema {pointer, document?}`**, defined in document_tools.cpp and built by `api::describeSchemaAt`.

- It answers from the same generated schema that `document.patch` refuses by.
- `pointer` is a document pointer. An array index or `*` means every element, and an array is described by its items: `/lights`, `/lights/0` and `/lights/*` are all the light.
- It returns each key with its type, `enum`, `minimum`/`maximum`, description, whether it is required and its `default`, sorted required first.
- When there is a guide for the block, it also returns `summary`, `example: {pointer, value}` (a pointer a patch can write to, with `-` to append) and `defaults`.
- An unknown pointer is `NOT_FOUND`, with the same `didYouMean` and `elsewhere` advice as a refused key.
- `document: project` describes the project schema, without guides.
- Annotations: read-only, idempotent, safe during a show (it loads nothing).

**The guide table (`api::blockGuides`)** is the one authored part. It holds a few blocks a scene author reaches for first:

- the top level, whose example is a basic test scene: a floor, a shadow-casting light, clouds and volumetric light;
- `/lights/*`;
- `/clouds`;
- `/clouds/lobes/*`;
- `/environment/volumetricLight`;
- `/environment`.

**Two of these blocks the schema leaves untyped: `clouds` and its lobes.** For them, the guide names their keys.

**Defaults come from the engine, never from the table:**

- a light's from `PunctualLight{}`, through the scene file writer (`Composition::authoredLightDefaultsJson`, which writes every field);
- clouds' from `Clouds{}.toJson()`;
- a lobe's from `CloudLobe{}`;
- volumetric light's from `VolumetricLight{}`.

The tests keep the table honest. Every guide's example is loaded through `document.validate`, on a private engine with the real loader: it must be valid, with no unknown key. Every guide's loader prefix must match a message the loader writes.

## Consequences

- The tool catalogue, docs/api/tools.md and Studio's generated tool ids gain `document.schema` (tools/gen_api.sh).
- A new block worth guiding needs one table entry; the test then requires its example to load.
- Typing `clouds` in the schema itself would need a parser key list for it (ADR-2152's completeness rule). That is left for when the clouds parser gets one.
