# ADR-2682: a loader refusal carries its block's shape

Status: accepted

## Context

The schema leaves some blocks untyped, `clouds` among them. A bad value in one of those passes the schema check and is refused by the scene loader. On 13 Dec the owner saw:

- "the engine refuses the patched scene: scene file '': clouds: 'lobes' (a lobes file path, or an array) is required unless there is a 'sea'"
- "... clouds: a lobe needs 'c' (centre) and 'r' (radius)"

Neither refusal said what a lobe looks like. The "scene file ''" prefix named a file a patched document does not have.

## Decision

`api::loaderAdvice` rewrites a `scene.parse` finding from `document.patch` (both the dry run and the install) and from `document.validate`:

- **The empty file prefix goes.** "scene file '': " is dropped; a real path is kept.
- **The message is matched to a block.** The loader's message is matched against the guide table's loader prefixes (ADR-2681), and the longest match wins, so "clouds: a lobe" is the lobe and "clouds:" is the block.
- **The finding gets a pointer.** Its `pointer` (and the error's `details.pointer`) is the block, for example `/clouds` or `/clouds/lobes`.
- **The finding gets a shape and an example.** It carries `shape` (the guide's summary) and `example: {pointer, value}`. For a guide that describes part of a block (a lobe), the example is the whole block (`/clouds` with lobes): the refused patch was adding the block, so a value for the part would have nowhere to go.
- **The message says all of it in words**, and names `document.schema` with the block's pointer.

The loader's own messages are unchanged. They still read correctly in a scene file's load warning.

## Consequences

- A loader refusal with no guide (an effect entry, say) keeps its message, minus the empty prefix.
- A new guided block lists its loader prefixes in the table, and the test requires them to match.
