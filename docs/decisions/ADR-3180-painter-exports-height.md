# ADR-3180: Painter's export includes the height map

Status: accepted

## Context

Painter's fixed export (glTF PBR Metal Roughness) wrote colour, ORM and normal only, so a Painter-textured model could
not use the engine's height maps (ADR-3147). Designer writes `<name>_height.png`, greyscale, white high; the model's
material takes it through `material.set_textures` (`maps.height`, `heightDepth`). glTF has no height slot.

## Decision

- After the preset export, the export step exports one more grey map per texture set from the document's height channel
  with a custom one-map preset, `<set>_height.png`, 8-bit. White is high, as Designer's; the depth in metres stays the
  caller's choice (`heightDepth`), so no scale or midlevel is baked in.
- It is optional: a set with no height channel still exports its other maps, and the result carries `heightNote`.
- `painter.texture` maps it to `maps.height` / `<asset>_height.png` and handoff.json lists it.
- Skills: painter-authoring lists the file; art-handoff says when a height map is worth handing on.

## Tests

Fake Painter writes the height file only when the export asks for it; the end-to-end case checks the step argument, the
file, the map name and the no-height-channel note. A real-Painter case checks the height map is written (run under the
lock).
