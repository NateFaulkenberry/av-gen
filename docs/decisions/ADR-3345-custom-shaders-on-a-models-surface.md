# ADR-3345: Custom shaders on a model's surface

Status: accepted for version 1; step 1 is built. Movement and scattered copies are not part of it.

## What is built, and what changed from the plan

One surface shader on a still model, through the tools, with its inputs, undo, save, Save As, live fallback and the guard.

- **It is a shader layer of a new stage, `surface`.** The plan had tools and parameters of its own (`material_shader.*`, `materialShader/<name>/`). The file format, header, inputs, project block,
  staged check, undo step, hot reload, Save As and bundles would have been the same code twice. So the shader tools take a source that defines `fn surface` and a `node` (and `material`), a project's
  `shaders` entry carries both, and an input is `shader/<name>/<input>`.
- **`base`.** The function gets the model's own material with its textures applied, and returns the same structure changed. The author samples no textures.
- **Where it goes.** The entity shader's text, with ten named pieces replaced: the program's evaluation becomes the call, and the texture reads after it go (they are in `base`). A piece that is missing
  or there twice is an error, and a test holds `pbr_shade.wgsl` to it. The engine's own shader files and pipelines are untouched.
- **Names.** The entity shader has hundreds of module names. The author's own get a prefix in both modules; messages and columns are put back.
- **Two uniform buffers for each version**, the standard ones and the inputs, not one shared 4 KB buffer: the bind group is per material anyway, and a new version can have other inputs than the one still drawing.
- **The check** compiles and times the function alone on a sphere that fills the picture, so a mistake is reported against the author's lines. The lit pipeline is compiled by the preview.
- **Skinned models are refused** until step 3. The other limits and refusals are the ones below.
- **Not measured yet:** the frame's cost, compile time and memory, and with them the limit of eight and the choice of building with every lighting feature on.

## Decision in short

The author writes one function that returns surface values: colour, roughness, metalness, emission, opacity and a normal. The engine keeps the lighting, so shadows, fog, reflections, effects and the
emission picture work as they do now. Version 1 covers plain and skinned meshes and does not move the surface. The function is put where a material program is evaluated today, before the lighting.

It gets the position, normal, uv, view direction, time, audio, beat, object identity, the model's textures and its inputs.

## Pipelines

Programs share one shader for the whole scene, so one that fails to compile takes the others back to the interpreter. A custom material gets a module and pipelines of its own: one for plain meshes and
one for skinned, each only if used. Its transparency and sidedness come from the material. Existing materials keep their pipelines and pictures.

- **How many:** eight custom materials in a scene, up to sixteen pipelines. The ninth is refused with a reason, by the check as by adding it and switching it on.
- **Compile time:** a program variant recompiles the same shader, and those took 1 to 46 s cold and 12 to 20 ms once cached (ADR-1812, ADR-1815). Metal compiles two at a time, so eight new materials could
  take minutes, once per machine.
- **Memory:** not measured anywhere in the code or records. Step 1 measures it, and the limit of eight stands or falls on it.
- **Feature switches:** program variants are rebuilt when the scene starts using, say, fog. Custom ones are built with every lighting feature on, so a show never waits for that. The worst
  measured cost of that is 5.6 ms a frame. Step 1 measures it on a model that fills the picture and on a small one, against the same material with only the scene's features. If the gap is over about 1 ms,
  the proposal becomes: build for the scene's features, rebuild in the background when they change, and keep the last good version meanwhile.

**Live.** A new material shows the model's plain material until its pipeline lands; a changed one keeps its last good version. The compile runs in the background, but the first cold variant on a machine
also stopped the picture for about 1.1 s when measured. So the tools are held during a show, as for shader layers, and opening a project starts building every custom material. An offline
render waits for all of them before its first frame, and stops with the material's name if one fails.

**Opening a project that is not cached.** It opens at once, with plain materials. A progress line says how many custom materials are left. Pressing Play in live mode before they are ready warns that they
show plain until then, and that the picture may stop briefly.

## Inputs and binding space

Up to 32 inputs, at most 512 bytes for a material. All eight fit in one 4 KB uniform buffer, read at an offset. Counted from the entity pass's layouts, fragment stage:

| Kind | Used now | With this | WebGPU default limit |
|---|---|---|---|
| Bind groups | 4 | 4 | 4 |
| Uniform buffers | 6 | 7 | 12 |
| Storage buffers | 5 | 5 | 8 (10 recorded on this GPU) |
| Samplers | 9 | 9 | 16 |
| Textures | 22 | 22 | 16 (already above it; the engine asks for the GPU's own limit) |

There is no fifth group, so the inputs join the material group, in a layout only custom pipelines use. The other pipelines are not touched. New textures of the author's own are not in version 1.

Inputs are ordinary parameters, `materialShader/<name>/<input>`, with the header a shader layer uses. Routes, macros, the timeline, MIDI and live controls then drive them with no new work, and moving one
never recompiles. Models that share a material share its values.

- **Skin that ripples:** bass drives ripple height, a drum hit restarts a ring from a point on the body, and a held chord raises the glow between ripples.
- **Crystal that shifts:** the melody's pitch turns the hue across the facets, brightness of the sound sharpens the roughness, and a knob moves from clear to frosted.

## Moving the surface

Refused in version 1. Normals alone are convincing for fine ripples, scales, facets and pores, seen from the front and with moving light. They fail where the outline should move, up close at a grazing
angle, and where a wave should cast a shadow. As a rule of thumb, not a measurement: good up to about 1% of the model's size, poor above 3%.

The engine already moves vertices of plain meshes for its breathing and pulsation effects, in the entry that the lit, depth and shadow passes share, so slow swelling works there today. Skinned characters
take only the shockwave's push, so rippling skin needs new work. A later version needs:

- the movement in depth, depth-with-normal and shadow passes too: up to five more pipelines for each material, smaller ones;
- last frame's inputs, so motion blur is right, and normals worked out again from the moved surface, about three times the movement's cost for each vertex;
- a declared largest movement, so the model is not cut off at the picture's or a shadow's edge;
- enough vertices, or the ripple is jagged;
- a decision on contact and picking, which use the unmoved shape.

## Scattered copies

An ordinary model placed many times works in version 1; each is its own draw. Scatter layers draw through another shader, with its own vertex stage and copy data. The
author's code is unchanged. They need a third pipeline for each material (15.9 to 23.9 s cold), exclusion from the city's merged draws, and a distance beyond which the plain material is used. See-through
materials are drawn solid there today, so a see-through custom material is refused on them.

## Safety and failure

- **Guard:** the layer rules carry over: counted loops only, no bindings, a work limit. The function may not discard pixels or read neighbouring-pixel differences; the engine passes those in.
- **Probe:** on a sphere that fills the picture, tiny first, with the time limit used for layers. Cost is the difference from the plain material at 1920x1080, with the limit of 25 ms.
- **Failure:** the material falls back to the last good version or the plain one, with the author's line. Invalid numbers are replaced, so one bad pixel cannot
  spread through bloom.
- **Not reached:** shadows and cutouts follow the model's own shape and texture. Glass refraction and the extra glossy reflection pass skip a custom material, which keeps environment reflections.
- **Path-traced and hybrid renders:** they cannot run it. They use the plain material, and say which models that was: `render.coverage` before the render, and the result's warnings and `trace.drawnPlain` after it, over all its frames. A glass model that wears a shader is traced as glass: the raster has it among its opaque surfaces, which a traced picture stands in for, so leaving it to the raster would lose it.

## What version 1 cannot do, and how it says so

The skill and the tool text state it plainly: the outline does not move, and scattered copies and path-traced renders use the plain material. The tools never let that pass in silence. Putting a custom
material on a scatter layer is refused with the reason. A path-traced or hybrid render names the materials it replaced, before it starts and in its result. `list` gives each material's state: ready,
building, or failed with the plain or last good version showing.

## Tools, preview, undo, save, export

`material_shader.check` takes the source, the node and its material. It previews the open scene with the camera framed on that model, and again from the scene's own camera. `add`, `set`, `remove` and `list` follow
the layer tools. The material is addressed as `material.set_textures` does it: node, then the material's name.

The layer block's pattern gives one undo step for each edit, the values included. The source is a file in the project's `shaders/` folder, a new one for each version. Save As, bundles and export must be told
of the reference, with a test that opens the copy elsewhere.

## Order and time

My own time on a free machine, mostly builds and GPU runs. Builds that take turns add to it.

1. One custom material on a plain mesh; measure compile, memory and frame cost; old pictures unchanged: 1.5 h. **Stop and report: the limits above depend on it.**
2. Inputs as parameters, save, undo, export: 1 h.
3. Skinned meshes and failure isolation: 45 min.
4. Guard, probe, preview, tools and the skill, with a rippling-skin and a crystal example: 1.5 h.
5. Path-traced stand-in, live and offline comparison, suites: 1 h.

Version 1 is about 6 hours. Scattered copies add about 3, movement about 6 more. Both are less certain.
