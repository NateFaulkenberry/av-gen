# ADR-3398: The harmony in the tools and in Studio

Status: superseded by ADR-3421

## Decision

- `harmony.get`, `harmony.set` and `harmony.remove`, over the project block, each one undo step. `bind` and `unbind` change
  single targets. A target that does not exist is refused. `harmony.get` lists targets that this scene lacks.
- `rehearsal.run` reports `harmony`: each chord as it was taken up, with its three colours.
- The block is not patchable through `document.patch`; its tools check it.
- Studio draws one row group (`ui/harmony_controls.hpp`): in Perform, always, disabled without a harmony; and the wheel at
  the top of the inspector's `harmony` group, above the parameters.
- In Perform the values are rides (ADR-2416): kept out of undo, recorded into a take, and asked about when a show ends. In
  the inspector they are edits.
