# ADR-3247: Marks are drawn from above into maps the ground reads

Status: accepted

## Context

Thousands of marks last a whole piece (ADR-3246). Every lit surface has to show those that lie in it, at any distance, without
a lookup for each. A map from above also covers whatever is over or under the place, a bridge and the ground below it.

## Decision

- **Three squares round one middle, 12, 48 and 192 m across, 1024 texels each.** The finest texel is 1.2 cm. A surface reads
  the finest that reaches it and is no finer than the picture, and the next takes over gradually.
- **Their middle is ahead of the camera, on a whole texel of the widest.** What is drawn at a place does not change as the
  camera moves.
- **Two targets**: how deep, the rim, how wet and the height of the ground there; and the stain. Each keeps the most of what is
  drawn into it, so the order of the marks cannot matter.
- **Each mark carries its ground's height and slope.** A surface further than 0.4 m above or below shows nothing of it. A place
  marked over another is drawn into a second set of squares, made only when one is needed.
  A mark goes with its neighbours at its own height until it lies over or under one of the same set; there it changes to the
  other, so a bridge that is walked up to from the ground it crosses is kept apart from that ground. Of three floors one over
  another, two share a set.
- **Characters, water, blended and unlit surfaces and plants that bend skip it.** Steep sides fade out.
- **Relief is shading**: the surface's direction, the far wall of a hole seen before its floor, and the dark a low light leaves
  in one. The ground's outline does not change.
- **Whole every frame**, from that frame's marks. Nothing is held from the frame before.
- **With no marks nothing is drawn or uploaded and no map is allocated**, only one-texel stand-ins, and a surface tests one number.

## Consequences

- 36 MB of maps once there are marks, 72 MB with a second storey.
- GPU time to draw the maps at 1080p (`[mark-cost]`, a hidden test; an upper limit, read at a machine load of about 120): 4,096
  marks, half of them within 12 m, 0.85 ms; 16,384, half of them within 12 m, 2.4 ms; the same number spread out, 0.3 ms. The
  middle one is the worst case and is over the 0.8 ms aimed at. It is accepted: only a crowd at the camera leaves that many, and a
  crowd wears the ground. No limit is put on the finest square.
- Two bindings of the frame's group, 22 and 23, and no more samplers.
- A mark beyond 96 m of the middle is not drawn.
- Seen along the ground at a print's own height, its edge is flat.
