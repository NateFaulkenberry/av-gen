# ADR-3166: material.set_textures retextures a scatter of a model

Status: accepted

## Context

A scatter (`scene.create_node {kind: "scatter"}`) is a procedural node whose mesh source is an imported model, drawn at
many placements (ADR-3123). `material.set_textures` accepted only model and terrain nodes, so the art agent could not
retexture a scattered rock without re-exporting the model.

## Decision

- `material.set_textures` takes a scatter of a model as `node`. Its materials are the model's own (the parts the scatter
  draws), and the maps are written to the node's `materialTextures`, the same key a model node carries. Every instance
  shows them: the flatten applies the maps to each part's material before the instanced draws are built, and a `uvScale`
  tiles that part's own copy of the mesh.
- Maps set on a model node also reach a scatter made from the same model file, unless the scatter has maps of its own.
  So setting textures on the source model retextures every instance of every scatter of it.
- Still refused, with the same recovery text as before: groups, and procedural nodes that do not draw an imported model.
- The scene schema types `materialTextures` on procedural nodes.

## Consequences

`tests/unit/test_material_set_textures.cpp` covers a scatter's own maps, a source model's maps, a material the model does
not have, and a group.
