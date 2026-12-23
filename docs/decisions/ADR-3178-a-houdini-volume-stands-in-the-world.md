# ADR-3178: A Houdini volume can stand in the world as a placed volume, and Inspect names its grid

Status: accepted

## Context

`avgen_export_volume` handed a volume over as the scene's air (`grid`, `field` and `environment` blocks). A volume that
should stand beside the fog in its own colour had no hand-over, and the Inspect panel drew an effect only as parameter
rows, which a name is not.

## Decision

- **The `.volume.json` carries a fourth block, `volume`**: the effect (`type: "volume"`) with its box where the VDB was made
  (the grid's bounds), `grid` naming the field the `field` block makes, and the default look. The art agent's helper
  writes it; the engine agent adds `grid`, `field` and this block in one `document.patch` (`/effects`, as the whole list when the scene has none, else `/effects/-`). The skills say
  when to choose which: the fog route when the volume IS the scene's air, the placed volume when it should stand in the
  world with a colour, glow or shadow of its own.
- **Name rows** are `EffectSchema::texts`. Inspect draws one picker per row over the scene's grid fields, under the
  effect's rows; a pick is one `document.patch` of the effects block, one history entry, refused when the project is not
  editable. The older Effects card draws the same rows.

## Consequences

- The `.volume.json` grew a key; nothing that read it before reads it differently.
- A name that is not a grid of the scene is shown as such in the picker, and the volume draws nothing for it.
