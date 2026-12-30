# ADR-3410: A picture file is a composition layer

Status: accepted

## Context

A logo is usually a file, not a font. The composition (ADR-083) had text and shapes, all drawn from one glyph texture, and refused images in its own menu. A picture plane in the scene goes through exposure and tone mapping, so its colours are not the file's.

## Decision

**A third layer kind, `picture`**, with the place, scale, rotation, anchor, opacity, blend, tint and times the others have. `size` is its height as a fraction of the frame's; the width follows the file. All of them are parameters. It is drawn in the composition's pass, in the layer's turn, from a texture of its own, and a shader of the stage `over` (ADR-3394) reads it with nothing added for it.

**The file is read when the layer is given it**, not while a frame is drawn: decoded, multiplied by alpha, and reduced step by step to a full set of smaller sizes, each pixel the mean of the area it covers. Multiplying first is what keeps the hidden colour of a clear pixel out of a soft edge. Layers of one unchanged file share the decoded copy. A side over 8,192 pixels is drawn from a half-size copy, and the layer says so. A file that changes on disk is read again when the project opens, as a texture is.

**Colour.** The numbers in the file are the numbers on the screen, read as sRGB. The decoder reads no colour profile, so a file in Display P3 or another profile looks less saturated than in an app that converts it, and 16 bits a channel become 8. Both are said, by name, in the panel and in the tool's answer.

**The file belongs to the project.** One the person chooses from outside is copied to `assets/textures`. `overlay.picture` takes only files that are in the project, by the rule `material.set_textures` has, and sends an agent to `asset.import` for any other: there is no new way to read a file. The project keeps a relative reference with size and hash, so a moved file is found again, and the layer's file is in the engine's list of referenced files, which Save As and a bundle copy.

**A missing file** leaves the layer, its values and its reference as they were through every save. The layer draws nothing; the panel, `overlay.list` and the project's list of unresolved references name it.

## Consequences

- PNG and JPEG only.
- A picture layer is a draw of its own and never joins its neighbours'. Its texture and the decoded copy take about 11 bytes a pixel together.
- The first frame with a new picture uploads it.
