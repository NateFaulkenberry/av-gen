# ADR-3110: material.set_textures points a model's material at texture images in the project

Status: accepted

## Context

A Substance Designer material (tileable, art/materials/<m>/) or a Painter export (art/work/<asset>/maps/) is a set of
PNG maps: baseColor (sRGB), ORM (R occlusion, G roughness, B metallic, linear), normal (OpenGL, Y+), emissive (sRGB).
The only way those reached the screen was inside a GLB, which meant a Blender export for every change of texture.
`asset.import` accepts a PNG but nothing assigned it to a model's material, and `material.list` exposes only
per-node emissive and roughness scales. The Substance plan (E1) asks for a tool that skips the Blender hop.

How an imported glTF's materials are held today: `loadGltf` gives each entity a `Material` (factors plus five
`TextureRef`s into the scene's texture table) and `Entity::materialName`, the glTF material's own name (`material<N>`
when it has none). A gltf node (`CompositionNode`) keeps the loaded asset and, at every flatten, copies its entities into
the scene with the node's own settings applied on top (ADR-1572 `program`, ADR-2020 `waterMaterials`). Those two are the
precedent: a per-node key, addressed by the material's name, applied at the flatten, written back with the scene.
Material programs (ADR-1642) carry their own textures in `.material.json` and are not involved.

## Decision

- **A gltf node's `materialTextures` key**, material name -> maps:
  `"materialTextures": {"Rock": {"baseColor": {"asset": "art/materials/rock/rock_baseColor.png"}, "orm": {...},
  "normal": {...}, "emissive": {...}, "uvScale": [2, 2], "normalConvention": "directx"}}`.
  Slots: baseColor, normal, orm, or the three single-channel maps occlusion, roughness, metallic (packed R, G, B at the
  flatten, one size required; not combined with `orm`), emissive. Each file is an `{"asset": path}` object, so the
  existing walk that finds every `asset` string finds these too. Written only when set; read for gltf nodes only.
- **A map set replaces its slot.** The slot's factor is reset so the image is the whole value: baseColor factor to
  white, roughness and metallic to 1 (and occlusion strength 1) under an ORM, normal scale 1, emissive colour white
  (and emissive intensity 1 when the model had none). The model's own texture in that slot is replaced; slots the set
  does not name are left as the model made them.
- **Images are decoded at the flatten**, once per (file, modification time, size, colour space) for the process, not
  through the registry's path-keyed cache (which never notices a re-baked file). baseColor and emissive are sRGB; the
  rest linear. Textures join the scene's table through the existing source-keyed sharing, so a file used by many
  materials uploads once. `normalConvention: directx` flips the green channel on load (the default, opengl, is what glTF
  and Designer's OpenGL output use). A map that fails to load is reported (log and project warnings, with the material's
  name) and the slot keeps the model's own.
- **`uvScale`** tiles a tileable material: the entity draws a copy of its mesh with UVs multiplied (one copy per mesh
  and scale; the model's own mesh and its LOD chain are untouched, so a tiled entity draws LOD 0).
- **The tool** `material.set_textures {node, material, maps?, normalConvention?, uvScale?, clear?, dryRun?}`:
  - paths go through the session's PathPolicy and must be inside the project (an `asset://project/` id or a
    project-relative path such as `art/materials/...`); outside is refused with PERMISSION_DENIED and a hint to import it
    first. Images must be 8-bit PNG, JPEG or TGA, 1 to 8192 pixels a side, checked by decoding;
  - an unknown node, material or slot is refused with `didYouMean` (from that model's own material names, the gltf
    nodes, the slot list) and the full list of the model's materials in the message;
  - `maps.<slot>: null` clears that slot, `clear: true` the whole material; slots not named are kept;
  - `dryRun` runs every check and the patch's dry run and changes nothing;
  - the answer is a few lines: `{node, material, set: {slot: "<file> WxH"}, cleared, textures, uvScale?,
    normalConvention, warnings, dryRun, changed}`, never the scene.
- **The edit goes through the scene document patch** (`document.patch`'s machinery, shared through
  `applySceneDocumentPatch`): the composition is rebuilt from the patched document, parameter overrides and routes are
  kept, the scene is marked as edited as a document so the next save writes `<project>.scene.json`, and a transaction's
  rollback restores it. Execution class Structural, live-show Never (a rebuild stalls the live frame), undoable.
- **Undo as one step.** `EditCapture` measures a new domain, every model node's `materialTextures`
  (`Composition::materialTexturesJson`), and `EditCommand::materialTextures` puts either side back
  (`setMaterialTexturesJson`), so a request that set textures is one undo entry with the other changes in it.
- **Save As copies the images.** `localizeReferences` already copies every `asset` string of the scene document into the
  project; an image extension (png, jpg, jpeg, tga) now lands in `assets/textures/`, and the scene is rewritten to the
  project-relative path. Nothing else in Save As changed.
- **Reads.** `scene.get_node` lists a model node's materials, with the maps (and uvScale, normal convention) of any that
  has an override; `material.list` adds `textureOverrides` ([{node, material, textures[]}]).
- **Role availability.** The orchestrator and the engine agent may call it (every non-art tool). The art agent's role
  allows only reads, `asset.import`, `asset.get` and `render.capture` (`roleMayCall`), so it does not get this tool;
  adding it is a one-line change in `src/ai/agent_roles.cpp` for whoever owns the art lane's role, left alone here.

## Consequences

- A Designer or Painter map set reaches a model in the scene with one call and no Blender export.
- A save, a reload, an undo and a Save As all carry the maps; none needed new machinery beyond the key itself.
- Tiling copies a mesh per (mesh, scale); a tiled entity has no LOD ladder. A model with many tiled materials pays
  memory for the copies.
- The override matches by material name, so two materials with one name take the same maps (the shared design makes
  material names unique).
- Not done: compressed textures (E2), height or displacement maps (never part of a GLB), per-node (rather than
  per-model-material) overrides on procedural mesh-source nodes.
