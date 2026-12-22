# The glTF export contract

What a model must be for AV Gen to load it, and what the engine does with each part of a glTF 2.0 file. Written
from the loader's behaviour (ADR-2160); an art tool that exports to this contract gets a model that loads with no
warnings. `asset.import` loads the model before it succeeds and reports what it found (`import`: meshes,
entities, materials, textures, lights, cameras, rigs, joints, clips, triangles, bounds, `warnings`,
`entityNames`, `materialNames`, `rigDetail`, `clipDetail`), so the import summary is the check: **an export is
right when `import.warnings` is empty and the counts are what you made.**

## Files

- **`.glb`** (one binary file) or **`.gltf`** with its `.bin` buffers and image files beside it. `asset.import`
  copies a `.gltf`'s dependencies into the project with it (`copied` lists them). Buffers may be embedded
  (`.glb`, data URIs) or external files; external images are read from the file path relative to the `.gltf`.
- **Images**: PNG or JPEG (decoded by stb_image), embedded in the `.glb` or as files. KTX2/Basis, WebP and DDS
  are not supported (the texture is skipped with a warning). HDR images are refused as material textures. A
  URI with a byte offset is not supported.
- **Required extensions.** A file whose `extensionsRequired` lists an extension outside the supported list
  below **does not load at all**: the parser refuses it and `asset.import` fails. Draco compression is the common
  case (exporters mark it required).

## Coordinates and units

- **Y-up, right-handed, metres**, as glTF defines them. The loader applies no axis or unit conversion: 1 unit
  is 1 metre in the world, and `scene.create_node` reports the node's world `bounds` in metres. Blender's glTF
  exporter writes this with its default `+Y Up` option and the scene's unit scale at 1.0.
- Node transforms (TRS or a matrix) are composed down the hierarchy and baked into each mesh's world transform
  inside the asset. The asset is then placed as one node (`position`, `rotationDegrees`, uniform `scale`).
- The scene used is the file's default scene (`scene`), else scene 0; a file with no scenes uses every node that
  is nobody's child. Hierarchies deeper than 256 are cut with a warning.

## Supported

| Feature | What the engine does |
|---|---|
| Meshes | Triangle lists only (`mode` 4). `POSITION` (required), `NORMAL` (generated, smooth, when absent or malformed), one UV set (`TEXCOORD_0`, or the set the material's textures name: see **UV sets and texture transforms** below), indices (generated when absent). Other attributes (`TANGENT`, `COLOR_n`, a second UV set) are not read. A primitive with another topology, no positions or out-of-range indices is skipped with a warning. |
| PBR metallic-roughness | `baseColorFactor` (alpha is opacity), `metallicFactor`, `roughnessFactor`, and the base colour, metallic-roughness, normal (with `scale`), occlusion (with `strength`) and emissive textures. Every texture multiplies its factor. Colour spaces are glTF's: the base colour and emissive textures are **sRGB** (decoded to linear before they multiply), metallic-roughness (G = roughness, B = metallic), normal and occlusion (R) are linear. Sampler wrap modes are kept, and a `NEAREST` mag filter is kept (it makes the texture nearest-sampled throughout). A material has **one sampler**, which every texture of it uses: its base colour texture's, or, when it has no base colour texture, its emissive texture's (so an emitter whose light lives only in its emissive map is sampled as that map asks). Give all of a material's textures one sampler. |
| Alpha | `alphaMode` OPAQUE, MASK (with `alphaCutoff`) and BLEND; `doubleSided`. |
| Winding | Front faces are counter-clockwise, as glTF defines them, and a material that is not `doubleSided` is back-face culled. **A single-sided mesh wound inside out draws nothing at all** (not its far side, as a strict glTF viewer would show): the depth prepass (which runs whenever ambient occlusion or another pass reads depth) is not culled, so the surface nearest the camera hides everything behind it and is then culled itself (measured on a clean-room export, ADR-2177). Recalculate normals outside in the art tool, or mark the material `doubleSided`. |
| Emission | Emitted radiance = `emissiveTexture.rgb` × `emissiveFactor` × `KHR_materials_emissive_strength`, as glTF defines it. The emissive texture is sRGB (decoded to linear); its alpha is not read. It is sampled through the material's UV channel (below), so its `texCoord` and `KHR_texture_transform` are honoured. **The factor is required**: glTF's default `emissiveFactor` is zero, and a zero factor emits nothing whatever the texture holds, so a textured emitter sets the factor (Blender writes (1, 1, 1) with an emission texture). A node's `emissiveBoost` multiplies the result, textured or not, and the route audit counts a surface as emitting when its factor and strength are non-zero. |
| Glass | `KHR_materials_transmission` (factor; the transmission texture is ignored with a warning), `KHR_materials_ior`, `KHR_materials_volume` (thickness, attenuation colour and distance). |
| Skins | One rig per skin, up to 256 joints. **Four influences per vertex**: `JOINTS_0` and `WEIGHTS_0` (weights are renormalised); `JOINTS_1`/`WEIGHTS_1` and beyond are dropped with a warning. `inverseBindMatrices` are read (identity, with a warning, when malformed). The rig includes the joints' ancestors, so an armature node above the skeleton can carry root motion. |
| Animation | Translation, rotation and scale channels whose target is a joint of a skin (or an ancestor of one), or a node that carries a plain mesh (or sits above one), with STEP, LINEAR and CUBICSPLINE interpolation. Each glTF animation becomes a clip on every rig it drives (`clipDetail` names them). A plain mesh the animation moves (it, or an ancestor) is one more rig, named `nodes`: a joint per such mesh node, up to 256, each primitive bound wholly to its node's joint; a file may have skinned clips, node clips or both. A node no animation moves stays a plain entity. |
| Morph targets (shape keys) | `POSITION` and `NORMAL` offsets per target, up to 256 targets a mesh (more: the mesh is drawn without them, with a warning); `TANGENT` offsets are not read (a vertex carries no tangent). A target with no `NORMAL` offsets gets them from its own shape. Names from `mesh.extras.targetNames` (Blender writes the shape key names). Default weights from the node's `weights`, else the mesh's. `weights` channels play as clips on the mesh's rig: a skinned mesh's own, or, for an unskinned mesh, a one-joint rig the import adds (the entity keeps its node's transform). At most 8 targets blend at once, the largest weights. A target whose offsets are not one `VEC3` per vertex drops the mesh's targets with a warning; a `weights` channel of the wrong width, or on a mesh with no targets, is dropped with a warning. |
| Lights | `KHR_lights_punctual` point, spot and directional lights become scene lights named `<node>/<light>`, placed with the node. Intensity, colour, range and cone angles are copied as the file states them; the loader converts no photometric units. |
| Cameras | Perspective cameras are read and counted; orthographic cameras are ignored with a warning. Use `camera.set` to frame a shot. |
| Other extensions | `KHR_texture_transform` (offset, rotation, scale and its `texCoord` override) is honoured through the material's UV channel (below). `KHR_mesh_quantization` is accepted by the parser. |

### UV sets and texture transforms

A vertex carries one UV, and every texture of a material is sampled through it. The loader fills it per
primitive from the **material's UV channel**: the `TEXCOORD_n` set and the `KHR_texture_transform` its textures
name, the transform applied as the extension specifies (T × R × S, rotation in radians counter-clockwise). When
every texture of the material names the same set and the same transform (or none), that is the channel, and an
emissive-only material always qualifies. When they disagree (for example a base colour on `TEXCOORD_0` and an
emissive map on `TEXCOORD_1`), all of them use `TEXCOORD_0` untransformed and `import.warnings` names the
material and each texture's set. A material whose textures name a set the primitive lacks falls back to
`TEXCOORD_0` with a warning.

## Dropped

| Feature | What happens |
|---|---|
| Node animation on a light or camera, or on a node that carries no mesh and has none below it | The channel is dropped; a clip left with no channel is dropped with a warning, and a file whose animations move nothing the engine draws warns that they are ignored. More than 256 mesh nodes moved by animation: the animation is not played (join the parts that move together). |
| Draco (`KHR_draco_mesh_compression`) | Not supported. Required (as exporters write it): the file does not load. |
| GPU instancing (`EXT_mesh_gpu_instancing`) | Not supported. Required: the file does not load; optional: the instancing attributes are ignored and the mesh draws once at its node. |
| Unlit (`KHR_materials_unlit`) | Not enabled: an unlit material is shaded as PBR (silently), and a file that requires it does not load. |
| Other material extensions | Clearcoat, sheen, specular, iridescence, anisotropy and the rest are not parsed: silently ignored, and refused when required. |
| Non-triangle primitives | Points, lines and strips are skipped with a warning. |

## Names are addresses

- **Node names** become entity names (`import.entityNames`; unnamed nodes are `node<index>`, and a mesh with several
  primitives gives `<node>/prim<n>`). Mesh names are not used.
- **Material names** are kept on every entity (`import.materialNames`; unnamed materials are
  `material<index>`). They are how the scene document addresses part of an asset: for example a glTF node's
  `waterMaterials` maps a material name to a water surface, and a name that matches nothing is reported with the
  names that would have. **Give every material a stable, unique name** in the art tool; renaming it breaks every
  reference to it.
- **Animation names** become clip names (`clipDetail`; unnamed animations are `animation<index>`), and skin names
  rig names (`rigDetail`).

## Checklist for an exporter

1. Triangulated meshes with normals and one UV set; no Draco; PNG or JPEG textures.
2. Faces wound counter-clockwise seen from outside (normals pointing out), or the material `doubleSided`.
   Y-up, metres, transforms applied or in the hierarchy (either works). A skinned mesh node's own transform is
   ignored, as glTF specifies: place a character through its joints' hierarchy.
3. Named materials, named nodes; one sampler per material.
4. Emission through `emissiveFactor` (non-zero) and `KHR_materials_emissive_strength` for values above 1. An
   emissive texture (sRGB) localises and colours it; keep the factor non-zero (white when the colour lives in
   the texture), and give all of a material's textures one UV set and one transform.
5. Characters: one skin, at most 256 joints, at most four weights per vertex; animation on the armature. A part that only moves rigidly (a door, a wheel) needs no armature: key the object and export node animation.
   A new part on a character (a horn, a lantern) is skinned to a bone in that one skin, not parented to the bone node;
   export every action (Blender: animation mode Actions), not the active one. Studio's art agent does both through
   the Blender prelude's rig helpers (ADR-3140), which also refuse to write over the model they were made from.
6. Import it with `asset.import` and read `import.warnings`: empty means the engine took everything you exported.
