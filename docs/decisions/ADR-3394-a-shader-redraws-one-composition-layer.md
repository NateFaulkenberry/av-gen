# ADR-3394: A shader redraws one composition layer

Status: accepted

## Context

A name or a mark over the picture should be able to glitch, wave or echo. The composition (ADR-083) is drawn last, after the tone mapping, so no shader layer reached it. Running the words through the late stage instead would have put them through exposure, grade and tone mapping, which cannot be undone exactly, and at the scene's size, which may be below the output's.

## Decision

**A new stage, `over`.** A shader that declares one input of TYPE `image`, as ISF writes it, redraws one layer of the composition. The renderer draws that layer alone into an RGBA16F texture of the output's size and the shader reads it: display colours, multiplied by alpha. What the shader returns is of the same kind, and is laid where the layer was in the stack, with the layer's blend mode, in place of it. A shader that returns what it read gives the picture back to within 1 step in 255, soft edges, outline and glow included.

**What is read is a layer, not text.** The composition cuts the draws of the layers asked for out of its joined draws, and neither side knows the other's kinds. Any later kind of layer is a source without more work here.

**The project names the layer by id** (`source`), so renaming it changes nothing. The tools take a name or an id.

**Opacity is how much of the effect shows**: the shader's result over what it read, as for a post layer (ADR-3390). At 0 the plain layer is drawn, by the path that has no texture. The layer is hidden with its own opacity.

**Several on one layer chain** in the shader list's order, each reading what the one before it made. It costs one pass and one texture each. Measured at 3840x2160 on the GPU's own clock, for a line of words and one effect: 0.18 ms for the composition alone, 0.32 ms with the effect. This is also what makes a look picker's crossfade between two of them continuous.

**When there is nothing to do nothing is done.** Without such a shader the composition's draws are the ones they were, bit for bit, and no texture is made. A source that is hidden or outside its times is not drawn and the shader does not run; one with a persistent target starts over when the layer comes back. A source that is gone leaves the shader drawing nothing, and `shader.list` says so. A shader that never compiled leaves the plain layer.

## Consequences

- The scene's bloom does not reach the words. An effect draws its own glow.
- Nothing bends the scene and the words together. A post or late layer acts on the scene alone.
- A layer whose blend is not normal and that draws several parts (a shadow under its letters) has those parts joined normally before the blend, so there the untouched copy differs slightly from the plain layer.
- An id is free again once the topmost layer is removed, so a layer made straight after takes the effect of the one it follows, as it takes its routes.
