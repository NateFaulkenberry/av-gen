# ADR-3197: Each part of a scattered model keeps its own material

Status: accepted (amends ADR-044 and ADR-1283)

## Context

A scatter of a model draws one object per material (ADR-044). A tree's trunk was drawn with gaps cut in it: the leaves'
cutout and leaf texture had reached the bark. Three faults:

- The flatten resolves the first part's material (the part with the most surface: the leaves) and writes it into the
  node's rest copy, which the per-frame parameters need. The other parts were then resolved against that same rest copy
  as "what the author wrote". Since ADR-1283 an authored cutout, texture, `doubleSided` and `unlit` reach every part, so
  the leaves' did. It happened in the first build of any node with a `material` block. The rest copy also survives into
  the next build, with a texture id from the scene before.
- A save wrote a `material` block for every procedural node, the engine's defaults when nobody had set one. Read back, a
  block means that somebody did (ADR-044), so the default colour replaced every part's own after one save and reopen, and
  the first fault then applied.
- A scatter added to an open scene registered its material parameters before the model had been resolved, so they started
  from the engine's default and it drew in that until the project was opened again. It also had no controls per part.

## Decision

- Each build starts the rest copy's material from the node's own (`procedural.material`), and every part is resolved
  against a copy of that, taken before the first part's result is written back.
- A save leaves `material` out when the source is a model, nobody set one, and it is the engine's default.
- `addNode` resolves the model's material, by the rule the build uses (`resolvePartMaterial`), before it registers the
  parameters.
- A block in a file is somebody's, whatever it says. A file saved before this may hold a block that only a save wrote. It
  has the default values, and so does one that somebody chose; the two cannot be told apart, so it stays. Taking the block
  out of the node gives the model its own materials back.

## Consequences

- A trunk is solid whatever its leaves are. A `material` block still sets the factors of every part, and a cutout or a
  texture named in it still reaches every part.
- A scene that already holds the default block keeps that colour, now without the gaps.
- `partMaterials` (ADR-2101) on the first part no longer leaks its program into the others on the next build.

## Tests

`test_scatter_node.cpp` `[adr3197]`: a tree with cutout leaves and solid bark, as made, after an edit elsewhere, after a
save and a reopen, and after both; and the same with a `material` block, including one that holds the default colour.
