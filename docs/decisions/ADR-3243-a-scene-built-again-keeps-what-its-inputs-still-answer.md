# ADR-3243: A scene built again keeps what its inputs still answer

Status: accepted. Extends ADR-3242.

## Context

Adding or removing a node builds the scene again from its list of nodes. On Glowmere Valley 3 that took about 0.4 s on the
window thread for a node nothing else depends on, and fifty of them in one transaction froze Studio for twenty seconds. Most of it
was work whose answer could not have changed: the walkable grid, where each character's feet touch in every clip, the boxes of
texts and generated shapes, the course of the water, a digest of every texture.

## Decision

- **A result is kept with everything it was made from, by value**, and given again only while all of it is equal. Equality is the
  type's own (`operator== = default`), so a field added later joins the comparison without a line here.
- **The walkable grid** (`entity::KeptNavGrid`): the terrain map, its ecology, the heroes, the clearances, the walking
  settings, the obstacles and the cell size. One grid is kept, the scene's own.
- **Foot contacts and phases** (`scene::RigAnalysis`): the skeleton, the clips, the joints and the contact settings. Two characters of one
  model share one answer. Only those of the rigs now in the scene are kept.
- **Water bodies** stay on their terrain node while its map and its flow settings are equal. The terrain they are measured against is
  asked for the depth of the water alone, which is the map's.
- **A text's box** is measured once and kept with the text's mesh. **A generated shape** keeps its box and no longer its mesh.
- **The texture digest keeps nothing.** It reads every byte each time, eight lanes at once. A digest that trusted a name or a pointer
  could miss a picture replaced in place.
- **Nothing is shared between projects** but the boxes, whose keys are the whole description of the shape.
- `test_kept_results.cpp` changes each input alone and expects a new answer. Each check was seen to fail with its input left out
  of the comparison.

## Consequences

- Play, scrub and render are what they were: a kept grid is the grid that would have been built.
- A terrain's height image is compared by the pointer it is held through. It never changes once made, and one read again is another.
- A text's mesh was already kept by its font's name and is not made again when the font's file is replaced while the program runs. Its box follows
  the mesh.
- What is kept is small: one grid (twelve bytes a cell, and the navigator holds the same one) with a copy of what it was made from, and one
  analysis for each different rig in the scene, whose clips are shared with the rig. The generated shapes' meshes are no longer held.
