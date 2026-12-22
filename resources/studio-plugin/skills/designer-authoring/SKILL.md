---
name: designer-authoring
description: How to make texture maps with Substance 3D Designer's tools: find a material, read its settings, render tileable PBR maps into art/materials, bake mesh maps, wear that follows a model (bake, generator, blend_maps), get the maps onto a model, and, when no library material fits, write your own Designer graph (.sbs) and compile it. Read before any designer.* call.
---

# Substance materials with the designer tools

Marker: AVGEN-SKILL designer-authoring

Studio runs Substance 3D Designer's command-line renderer for you, with no window, on the CPU, in the art sandbox. It turns
a Substance material (`.sbsar`: a procedural graph with settings) into texture maps. Use it when the request is about a
**surface**: stone, brick, rust, bark, fabric, wet cobbles, painted metal, worn plastic, a tiling floor or wall. Use Blender
for shapes and for putting maps on a model; Designer never makes geometry.

## The loop

1. `designer.list_materials` with a few words (`"query": "cobble"`, `"rust metal"`) or a group (`materials`,
   `procedurals`, `generators`). Substance 3D Painter installs a few hundred materials Studio can use in place; their
   references start with `painter:`. The project's own compiled materials are listed too.
   **The person's own library comes first.** They fill a folder with `.sbsar` files downloaded from Substance 3D Assets
   (Settings > Claude > Agents > Material library). Its materials show with `"source": "library"` and their folder as
   `group`; take one by `library:<group>/<name>`, by `<group>/<name>` or by its name. Search it first, with words from the
   request: `designer.list_materials` with `"category": "library"`. Studio reads the file where it
   is, read-only; never copy it into the project. When nothing in the library or Designer's bundled set fits, write a
   graph (below). Only when neither fits, bring in a CC0 texture set (`reference.fetch_texture_set`, art-apps). Blender
   stitching is the last resort.
2. `designer.info` on the one you picked. It lists each graph's **settings by identifier and type**, its image inputs,
   its presets and the maps it makes. **Never guess a setting name**: a name the material does not have is refused, with
   the valid names in the error.
3. `designer.render` with `name` (what to call the result), and any of `preset`, `params`, `seed`, `size`.
   - `params` take the identifiers from `designer.info`: FLOAT1 a number, FLOAT3 `[r, g, b]` in 0..1, INTEGER1 a whole
     number, STRING text. There are no ranges in the report: most amounts are 0..1; colours are linear 0..1.
   - A preset first, then `params` on top of it, is the quickest way to a look.
   - `seed` gives a different variation of the same material.
   - `size` is a power of two: 1024 for props and quick looks (about 15 s), 2048 for hero surfaces (about a minute).
     Start at 512 or 1024 while choosing, then render the final once.
4. Look at the result before going on: the base colour map is a plain PNG you can read.

## Where the maps go and what they are called

Tileable (not tied to one model): `art/materials/<name>/`. For one model: pass `asset` and they go to
`art/work/<asset>/maps/`. Each file starts with `name`:

| file | holds |
|---|---|
| `<name>_baseColor.png` | colour, sRGB |
| `<name>_orm.png` | R ambient occlusion, G roughness, B metallic (glTF's packed map) |
| `<name>_normal.png` | tangent-space normal, **OpenGL** (glTF's and AV Gen's convention) |
| `<name>_height.png` | height, white high: the material's `height` map in AV Gen, with its depth in metres (art-handoff), on a model or on the terrain's ground and rock (where it also decides where rock shows through the ground); also Blender's displacement |
| `<name>_emissive.png`, `<name>_opacity.png` | when the material makes them |
| `handoff.json` | which material, graph, settings and seed made these maps |

Every render also writes `art/preview/<name>_designer.png`: the material on a lit plane, then the maps side by side.
The person sees it as a card in Create; tell them which one to open.

The source is `art/src/designer/<name>.recipe.json`, which Studio writes on every render: the library material and the
exact arguments of the call (`arguments`). To remake the maps, or to vary them, call `designer.render` with those
arguments (change `seed`, `params` or `size` for a variation, and `name` to keep both). Never copy the library `.sbsar`
into the project; a material the project owns is an `.sbs` in `art/src/designer/`, compiled with `designer.cook`.

Substance materials write DirectX normal maps; Studio turns them to OpenGL and says how it decided in the result's
`normal`. If a surface looks lit from below, render again with `normalFormat: "opengl"`.

## Putting the maps on a model

**A model already in the scene** (imported earlier, or the person's): do not rebuild it in Blender. You cannot change
the scene yourself; the orchestrator (or the engine agent) puts the maps on with `material.set_textures`. Hand them
over in your final report: the model node and the material name each set is for, the files by slot (`baseColor`,
`orm`, `normal`, `emissive`, `height`; 8-bit PNGs, as Studio writes them), `normalConvention: opengl`, for a tiling
material the tiles per UV unit (`uvScale`, e.g. 4 for a 2 m tile on an 8 m floor), and for a height map how many metres
its black sits below its white (`heightDepth`; the art-handoff skill says how to choose it). For the terrain's
`ground` or `rock` set, say which set it is, the tile size in metres (`tileMetres`), each set's height map and depth, and
for rock that should show through flat ground a `cover` (art-handoff has the numbers).

**A new model you are making:** the maps go on it **in Blender**, then the GLB is exported and imported as usual (see
the art-handoff skill):

- In `blender.run`, load the PNGs from the project's `art/` folder, build a Principled BSDF with base colour (sRGB), a
  Separate Color on the ORM map (G to Roughness, B to Metallic; the glTF exporter writes occlusion from a glTF Material
  Output's Occlusion socket, or skip it), and the normal map through a Normal Map node (non-colour).
- For a tiling surface, scale the UVs (or a Mapping node) so a tile is a sensible size in metres, e.g. one tile per
  2 m of floor.
- Export the GLB to `art/out/` and `asset.import` it.

## Baking for a model

`designer.bake_mesh_maps` bakes from a model in the project (GLB, FBX or OBJ with UVs) into
`art/work/<asset>/maps/<asset>_<map>.png`: `ambientOcclusion` (written `_ao`), `curvature`, `thickness`, and
`worldNormal` and `position`, which generators use for triplanar grunge. `size` is the maps' width in pixels. Pass
`high` to bake AO, curvature or thickness from a detailed version onto a simple one.

## Wear that follows the model (when Painter is not offered)

1. `designer.bake_mesh_maps` with `maps: ["ambientOcclusion", "curvature", "worldNormal", "position"]` and a `size`.
2. `designer.render` a generator with the bakes as `inputs` and `maps: ["output"]`, at the same `size` and with the
   model's `asset`: `painter:generators/mg_metal_edge_wear` (edges), `mg_dirt` (cavities), `mg_dripping_rust`.
   Its inputs are named `ambient_occlusion`, `curvature`, `world_space_normals`, `position`; `designer.info` lists its
   settings (`Wear_Level`, `dirt_level`, ...). The result's `maps.output` is the mask.
3. `designer.render` the clean material and the worn one at the same `size` (for example `metal_polished` and
   `metal_rust`).
4. `designer.blend_maps` with `under` the clean set's `maps`, `over` the worn set's, `mask` the generator's output,
   and `asset`: the clean surface where the mask is black, the worn one where it is white. `strength` (0..1) and
   `invert` adjust it. Every map must be the mask's size. It writes `<name>_<map>.png` and the recipe
   `art/src/designer/<name>.recipe.json`.
5. Put the result on the model as above.

## Your own graph (only when no library material fits)

Render a library material first: there are hundreds, and `designer.info` shows how far their settings go. Write a graph
only when none of them can make the surface (a specific pattern, a logo-like layout, a combination no material offers).

### Read before you write

Designer's own docs are installed with it; read them in place (no process, safe at any time):

- `designer.search_docs` with words (`"paraminput defaultWidget"`, `"compInstance outputBridging"`), optionally a
  `section`: `reference` (the `.sbs` XML format), `python` (the Python API), `samples` (Python that builds graphs),
  `templates` (the material templates), `library` (Designer's library graphs, by name and description).
- `designer.read_doc` with a page from the results: `reference/sbs_reference`, `library/clouds_1`,
  `templates/10_01_scan_pbr_metallic_roughness`. Long pages come in parts: pass `nextOffset` as `offset`.
- Model your graph on a small library graph (`library/normal_color`, `library/clouds_1`) or a template: copy its
  structure and element order, not its content. The reader is strict: a missing member (a `<defaultWidget>` without
  `<options/>`) is an error with its line and column.

### Compile

`designer.cook` with `name` and `xml` (the whole graph): Studio checks it, keeps it as `art/src/designer/<name>.sbs` (the
source; write it again under the same name to change it) and compiles it to `art/materials/<name>/<name>.sbsar`. Then
`designer.info` and `designer.render` take that material like any other. An `.sbs` already under `art/src/` compiles
with `sbs` instead. Studio refuses, before anything runs: XML that is not well-formed (with the line), a DOCTYPE, a
graph over 2 MB, and any file reference other than Designer's own packages (`sbs://<name>.sbs`, `sbs://resources/...`),
the package itself (`?himself`) or a file inside the project below the graph's folder; never `..`, `file:` or an
absolute path outside the project. A compile that fails says why in a line or two (often with the line and column):
fix that, cook again.

A compile can also come back as a success with `warnings`: the compiler reported an error, but the material was rendered
and works, so it is kept; read the warnings, they often name a node you left connected to nothing. If the package has
several graphs and only some work, the result lists `graphs` (the ones kept in the material) and `droppedGraphs` (each with
what was wrong); your source still holds the broken ones, so fix them and cook again. If nothing works the call fails with
the compiler's error and what was wrong.

### The smallest working graph

One colour setting, one uniform-colour node, one base-colour output (compiled and rendered on Designer 16):

```xml
<?xml version="1.0" encoding="UTF-8"?>
<package><identifier v="tint"/>
<formatVersion v="1.1.0.202601"/><updaterVersion v="1.1.0.202601"/>
<fileUID v="{00000000-0000-0000-0000-000000000001}"/><versionUID v="0"/>
<dependencies/>
<content><graph><identifier v="tint"/><uid v="1000"/><graphtype v="material"/>
<paraminputs><paraminput><identifier v="color"/><uid v="1001"/><type v="2048"/>
 <defaultValue><constantValueFloat4 v="0.6 0.3 0.2 1"/></defaultValue>
 <defaultWidget><name v="color"/><options/></defaultWidget></paraminput></paraminputs>
<graphOutputs><graphoutput><identifier v="basecolor"/><uid v="1100"/>
 <usages><usage><components v="RGBA"/><name v="baseColor"/></usage></usages></graphoutput></graphOutputs>
<compNodes>
 <compNode><uid v="1200"/><GUILayout><gpos v="-80 0 0"/></GUILayout>
  <compOutputs><compOutput><uid v="1201"/><comptype v="1"/></compOutput></compOutputs>
  <compImplementation><compFilter><filter v="uniform"/><parameters><parameter><name v="outputcolor"/>
   <paramValue><dynamicValue><rootnode v="1210"/><paramNodes><paramNode><uid v="1210"/>
    <GUILayout><gpos v="0 0 0"/></GUILayout><function v="get_float4"/><type v="2048"/>
    <funcDatas><funcData><name v="get_float4"/><constantValue><constantValueString v="color"/></constantValue>
    </funcData></funcDatas></paramNode></paramNodes></dynamicValue></paramValue>
  </parameter></parameters></compFilter></compImplementation></compNode>
 <compNode><uid v="1300"/><connections><connection><identifier v="inputNodeOutput"/>
   <connRef v="1200"/><connRefOutput v="1201"/></connection></connections>
  <GUILayout><gpos v="176 0 0"/></GUILayout>
  <compImplementation><compOutputBridge><output v="1100"/></compOutputBridge></compImplementation></compNode>
</compNodes>
<baseParameters/>
<root><rootOutputs><rootOutput><output v="1100"/><format v="0"/><usertag v=""/></rootOutput></rootOutputs></root>
</graph></content></package>
```

- Every `uid` is a unique number in its graph. A connection names the node (`connRef`) and, when the node has several
  outputs, which one (`connRefOutput`, a `compOutput` uid). A connection to a uid the graph does not have fails the
  compile.
- `comptype` 1 is a colour image, 2 greyscale.
- Use a library graph as a node: add `<dependency><filename v="sbs://clouds_1.sbs"/><uid v="77"/><type v="package"/>
  <fileUID v="0"/><versionUID v="0"/></dependency>`, then a node with `<compInstance><path
  v="pkg:///clouds_1?dependency=77"/><parameters>...</parameters><outputBridgings><outputBridging><uid v="(its
  compOutput uid)"/><identifier v="Clouds"/></outputBridging></outputBridgings></compInstance>`. Read the library graph
  for its output identifiers and its settings (`library/clouds_1`).

### Exposing settings

A `<paraminput>` is a setting `designer.render` can change: `identifier` (lower case, what `params` uses), `uid`,
`type`, `defaultValue`, `defaultWidget` (with `<options/>`, or `default`/`min`/`max` options for a slider). Types:
256 FLOAT1 (`constantValueFloat1`), 512 FLOAT2, 1024 FLOAT3, 2048 FLOAT4 (a colour), 16 INTEGER1 (`constantValueInt1`),
32 INTEGER2, 4 a switch (`constantValueBool`). A node uses it through a `dynamicValue` whose `paramNode` is
`get_float1`/`get_float4`/`get_integer1`/`get_bool` with the identifier, as `outputcolor` above; the same works for a
library node's parameter. `designer.info` on the compiled material lists the settings: check them there.

### Naming the outputs

Give each `graphoutput` a usage, and `designer.render` writes it under the shared names: `baseColor` ->
`<name>_baseColor.png`; `roughness`, `metallic`, `ambientOcclusion` -> packed into `<name>_orm.png`; `normal` ->
`<name>_normal.png` (write DirectX, Substance's convention, or say `normalFormat`); `height`, `emissive`, `opacity` ->
their own files. An output with no usage is written only when asked for by its identifier in `maps`. Make outputs
greyscale (`comptype` 2) for roughness, metallic, occlusion and height.

### Inspect, look up and edit a graph in small steps

Prefer these three tools to rewriting a whole graph's XML: they check what the compiler does not.

- `designer.inspect_graph` with `sbs` (`art/src/designer/<name>.sbs`, or `designer:<package>` for one of Designer's own
  packages, to learn from) gives a compact map: each graph's exposed settings, image inputs and outputs, and every
  node with its `id`, `type`, the settings set on it (`"=name"` when it follows an exposed setting), what it reads (`in`:
  input name to node id, or `node.output`), and its output ids (`out`). `problems` lists what is wrong (a connection to a
  node that does not exist, an input a node does not have, an image where a value is wanted, a loop, a misspelled
  setting, a value of the wrong type, a node reading an exposed setting that is not there). A big graph comes in parts:
  pass `nextNodeOffset` as `offset`.
- `designer.node_catalogue` finds the nodes you can use, read from the installed Designer: the atomic nodes (blend,
  levels, blur, gradient, warp, uniform colour, ...) and library graphs. Search by words, or pass `node` for one in full:
  image inputs, outputs, and every setting with type, default and choices. Use the names exactly as written. Nodes that
  need a function graph or an image resource are marked: write those with `designer.cook`. To read several nodes in full,
  pass `nodes` (a list of up to 8, each `{node, package}`) in one call instead of one call per node; search once for the
  area, then read the candidates together, and do not look up a node you have already read.
- `designer.edit_graph` takes `sbs` (or `name` to start a new empty graph) and `edits`, applied in order:
  `set_param {node, name, value}`, `set_default {setting, value}`, `add_node {type | library (+package), as, params,
  inputs}`, `remove_node {node}`, `connect {node, input, from}`, `disconnect {node, input}`, `expose_input {id, type,
  default, min, max, group, as}` (a setting, or an image input with `image_color` / `image_gray`), `expose_output {id,
  from, usage}`, `remove_output {id}` (the exposed output and its output node go together; to replace one, remove it and
  expose it again), `bind_param {node, name, setting}`. Every node also takes Designer's common settings: `randomseed`,
  `outputsize` (log2 width and height), `format`, `tiling`, `pixelsize`, `pixelratio`. A source that is just a node id
  works when the node has one output, or one output named `output` among several; otherwise write `node.output`. A source is a node id, `node.output`, or a name given with `as`
  earlier in the call. Values: a number, a list for vectors and colours, true/false, text. If any edit cannot be applied
  or would break the graph, nothing is written and the reason comes back. Otherwise the previous file is kept as
  `<name>.sbs1`, the graph is compiled to `art/materials/<name>/` and rendered small: `proof.outputs` gives each
  output's mean RGBA and, when the graph compiled before, `changed` and `before`. Read it. An output that came out black or
  unchanged when you meant to change it is a wrong edit even though the compile worked. `check: true` only checks.

An edit is all or nothing. Do not render, or read, the maps an edit adds until that edit has come back successful: they
do not exist before it, and a render started beside it fails.

A usual order: inspect, search the catalogue for the node, edit, read the proof, render the material at a real size with
`designer.render` and look at the maps.

### Combining two materials at the map level

To mix two surfaces (a base and a layer over it, a worn and a clean version) do not use one compiled material as a node of
another: that copies the whole material into the new one, which is huge and slow. Render each material's maps with
`designer.render` first, then combine the PNGs in a small graph of your own:

1. `designer.edit_graph` with `name` starts a new graph. Expose one `image_color` input per colour map and one `image_gray`
   input per greyscale map for each surface (base colour, height, ...), plus a `float` setting for how much of the layer
   shows.
2. Make the mask in the graph (a noise through a `histogram_scan`, or a gradient, or the layer's own height) and bind
   its position to the setting with `bind_param`.
3. Add one `blend` per map with the mask as `opacity`: colour blended with colour, height with height; or pick the winner
   by height (blend the heights, then use a `levels` of their difference as the mask for the other maps).
4. `expose_output` each result with its usage (`baseColor`, `height`, `roughness`, ...).
5. Render the combined graph with `designer.render`, passing the PNGs through `inputs` (each is a file under the
   project), and look at the result. Change only the setting to vary the mix. For wear that follows one model, use
   `designer.blend_maps` with a baked mask instead.

The combined graph is a few kilobytes, compiles at once and never holds a copy of the surfaces it mixes.

### Building a layered natural surface

When no library material fits, build the surface from layers instead of stitching it in Blender. Read what it should
look like from the request and its references; the method is the same whatever the surface:

- **Base:** a coarse noise (`clouds`, `perlin_noise`) for the large variation and a finer one for the grain, blended with
  `blend` nodes; drive the colour from a gradient map sampled from the references.
- **Masks:** a `histogram_scan` or `levels` on a noise gives where a second layer grows or collects; use the same mask
  for its colour, roughness and height, so the maps agree.
- **Scattered elements:** pieces that sit on the surface are a `tile_sampler` (or `shape_splatter`) of small cells with
  random rotation and size; each cell adds to the height and to the colour.
- **Height first:** build the height as one greyscale output, then derive the normal (`normal` node, intensity about
  1 to 3), the ambient occlusion and the colour masks from it. One height, consistent maps. Expose it as the `height`
  output so the engine can draw it with depth.
- Expose a seed and two or three settings as `paraminput`, so one graph gives variations.

## Limits

- One Designer run at a time; a run is cut off when a show starts and when the person presses Stop: do not retry a
  run that was cut off, say so.
- No GPU, no network, nothing outside the project. Sizes up to 4096.
- If the designer tools are not offered, Designer is not installed: use Blender materials and say why.
