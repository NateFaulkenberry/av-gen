# ADR-3232: Imported models are ground and plants

Status: accepted

## Context

Most scenes are models from other programs: the ground is a mesh, the plants are meshes, and nobody has prepared
either. The engine's own ground questions are answered by terrain only, so a foot on an imported floor stood on nothing.

## Decision

- **Ground** is the first surface straight below a point just above the sole, whichever of the terrain or a model is
  higher. So a floor, a bridge or a ledge hides what is under it, a ceiling is never ground, and the underside of an
  overhang is not reached. A mesh is indexed when something first comes over it.
- **What a surface is made of** comes from names, in this order: a known word in the material's name, a known word in
  the node's, the material's name tidied ("M_Lunar_Regolith" is "lunar regolith"), the node's, then the kind of thing it
  is. Terrain answers with the name of its strongest biome. Names are free: "singing moss" is as good as "snow".
- **A plant** is a node tagged `plant`, or one whose name, asset, own part or material says so, or a scatter layer that
  is one. A plant modelled inside its ground's file counts by itself. Its root, its height and how much of it a body
  pushes against come from the mesh. The tag `solid` says a thing is not a plant.
- A plant modelled as one wide flat sheet is ground, whatever it is called.

## Consequences

- Contacts know more ground than foot IK does. Feet still follow terrain only, so existing scenes keep their poses; a
  foot can be reported a few centimetres off an imported slope and be drawn there too.
- A model that moves is not ground for something else yet.
