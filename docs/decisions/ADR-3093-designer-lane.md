# ADR-3093: Substance 3D Designer on the art lane (phase 1: render, cook, bake)

Status: accepted

## Context

The art agent makes models in headless Blender (ADR-2419) and, with the sister-apps work, in Houdini (ADR-3091, 3092).
Surfaces (stone, rust, bark, fabric, wet cobbles) are what Substance materials do best, and the owner has Substance 3D
Designer 16 and Painter 12 installed. The research (128-substance/01-research-and-plan.md, decisions D1-D10 approved
2026-12-19) measured Designer's command-line tools on this machine:

- `sbsrender`, `sbscooker` and `substance3d_baker` run with no licence check: with the network, the Keychain, Adobe's
  folders and Adobe's licensing helper all unreachable, they render, compile and bake.
- With IOKit denied the renderer reports it found no GPU and renders on its CPU engine (`--engine neon`); the baker runs
  on the CPU with `--cpu`. A 1024 render of five maps at 8-bit takes about 15 s; 2048 of six at 16-bit about 72 s.
- `sbsrender` silently ignores a setting name the material does not have (exit 0), accepts out-of-range values, fails
  with exit 47 when its output folder does not exist, and writes 16-bit PNGs by default.
- The materials' normal maps are DirectX (green down); glTF and AV Gen read OpenGL. Measured on rock_face: the green
  channel correlates -0.92 with the height map's downward slope.
- Cancel by killing the process group leaves no partial file.
- Painter installs about 950 `.sbsar` materials, generators and patterns with itself; read in place, they are a
  library the agent can use without anything being copied (D2).

## Decision

A `DesignerLane` (src/ai/designer_lane.{hpp,cpp}) gives the art agent five tools, each one fresh process of a Designer
command-line tool in the art sandbox:

| tool | what |
|---|---|
| `designer.list_materials` | the project's `.sbsar` files and Painter's bundled ones (`painter:<group>/<path>`), by words or group; no process |
| `designer.info` | `sbsrender info`, parsed: graphs, settings (id, type), image inputs, presets, outputs with usage; cached by file size and time |
| `designer.render` | a material rendered to maps in `art/materials/<name>/` (or `art/work/<asset>/maps/`) |
| `designer.cook` | a project `.sbs` compiled to `art/materials/<stem>/<stem>.sbsar` |
| `designer.bake_mesh_maps` | AO, curvature, thickness from a project mesh to `art/work/<asset>/maps/<asset>_<map>.png` |

What Studio does around the renderer, because the renderer does not:

1. **Every name is checked before anything runs**: settings by id against `sbsrender info`, with type and arity
   (FLOAT3 takes three numbers), presets, image inputs (project files only), and maps. A refusal lists the valid names.
2. The output folder is made, 8-bit PNG is asked for, `$outputsize` and `$randomseed` come from `size` (a power of two,
   32 to 4096) and `seed`.
3. The maps are written under the shared art-folder names: `<name>_baseColor.png`, `<name>_orm.png` (R occlusion, G
   roughness, B metallic; glTF's defaults for a missing map; glossiness inverted when there is no roughness),
   `<name>_normal.png`, `<name>_height.png`, `<name>_emissive.png`, `<name>_opacity.png`, outputs with no usage by their
   id when asked for, and a `handoff.json` naming the material, graph, settings and seed.
4. **The normal map is written OpenGL.** When the material has a height map it is rendered too (and not written unless
   asked for) and the normal map's convention is measured against it; otherwise it is taken as DirectX, Substance's
   convention. The result says which. `normalFormat` overrides.

The sandbox is the art lane's profile (`artSandboxProfile`: no network, writes only to `art/` and the lane's scratch,
the home folder unreadable except the project, exec only of the three tools by exact path, signals only inside the run,
never `~/.claude` or the Keychains) with `denyGpu` (no GPU: the show owns it) and Adobe's own folders in `neverOpen`
(`~/Library/Application Support/Adobe`, `~/Documents/Adobe`, `~/Library/Caches/Adobe`), plus a last rule closing
`~/Library/Preferences/com.adobe.*` by name prefix (those files sit loose beside everyone else's). A project inside one
of those folders is refused. The tools' HOME
and TMPDIR are the lane's scratch; their environment is built from nothing.

One run at a time; a run is refused during a show and cut off (process group killed) when one starts or the person
presses Stop; 5 minutes per call. A cut-off render leaves nothing in the art folder: Studio writes the maps only after a
whole render, from the scratch folder.

On the art lane (ADR-3091): the five tools are `ArtToolSpec`s of the app `designer`, so they are the art agent's alone
and offered only while Designer can run; `ArtLane` holds the `DesignerLane`, lists its `AppStatus` (no window, CPU only,
no licence port; capabilities `cpuOnly`, `maxSize`, `bundledMaterials`) in `status().apps`, dispatches `designer.*` to
it and cancels it with the rest. With Designer available the art role text names the designer tools and the art agent
preloads the `designer-authoring` skill; the `art-apps` chooser has Designer's rows (surfaces and materials; wear that
follows a model) and a chain (maps on a model through Blender). Settings > Claude > Agents has a Substance 3D Designer
path (empty: /Applications); Painter's materials are found where Painter installs them.

Not in this phase: assigning a texture to an imported material's slot (E1). Today the maps reach the engine on a model:
the agent builds the material in Blender from the PNGs and exports the GLB, which `asset.import` takes.

## Proof

- `tests/unit/test_designer_lane.cpp`: parsing `sbsrender info` and the render report, the normal-convention
  measurement both ways and the flip, ORM packing, the shared names, the tool table's text.
- `tests/integration/test_designer_lane.cpp`, against the real sandbox with a stand-in for the three tools
  (tests/tools/fake_substance.cpp): reading `~/.claude`, the Keychains, each Adobe folder or the home folder, writing
  outside `art/` or into Adobe's preferences, connecting to a listening localhost port, exec, signalling an outside
  process and opening the GPU are all EPERM (the GPU check has a positive control outside the sandbox); render end to
  end; every misspelt name refused with nothing run; the normal map both ways; cancel by flag and by `cancelRunning`
  with nothing left behind; list, cook and bake.
- The same file, on the art lane: the tool table, roles and skills with Designer on and off; end to end through the
  fake `claude` (list, info, render of a wet cobblestone material into `art/materials/wet_cobble/`, listed on the
  delegation; the engine agent is refused); a show starting mid-render cuts it off (process group gone, nothing written,
  the call held). Settings round-trip.
- Studio E2E `regress.designer-floor-texture` (real input): the person types the Designer path into Settings, then asks
  Create "give the floor a wet cobblestone texture"; the maps and handoff land in the project's `art/materials/`.
- Hidden `[.substance-designer]`: the real Designer renders Painter's rock_face, read in place, and the normal map on
  disk measures OpenGL; nothing rendered is kept.

## Amendment (2026-12-20): the recipe is the source; the preferences prefix is the shared rule

- Every `designer.render` writes `art/src/designer/<name>.recipe.json`: the tool, the call's arguments as given (the
  library material and every setting), the graph and the maps written. Calling `designer.render` with its `arguments`
  makes the same maps. It is the source ADR-3091's amendment names for a library material; the library `.sbsar` is never
  copied into the project. The result's `source` names it. `handoff.json` stays beside the maps for the next step.
- The Designer profile closes `~/Library/Preferences/com.adobe.` through `ArtSandbox.neverOpenPrefixes`, inside the
  shared never-open rule, instead of a rule of its own appended after the profile.

Proof: `test_designer_lane.cpp` (the recipe's arguments equal the call's, a replay renders the same base colour, no
`.sbsar` copied, `source` named, the recipe among the produced files; the prefix sits in the rule that closes Claude
Code's folder and nowhere after it). Both failed before the change.

## Amendment (2026-12-20): phase 2, wear that follows a model

- **The baker's size is in pixels.** `substance3d_baker --output_size` takes pixels, not the renderer's power of two:
  phase 1 passed `10,10` for a 1024 bake and got a 10 px map. The stand-in took the same wrong reading, so the tests
  agreed with the defect; it now reads pixels as the real one does. A 256 px bake of a real model is 256 px wide.
- **Two more bakes**: `worldNormal` (`Normal.TangentToWorld`) and `position` (`Position.Rasterised`), the
  `world_space_normals` and `position` inputs Painter's generators use for triplanar grunge. Those bakers read the low
  model alone and refuse the high-poly option (measured), so the lane passes neither.
- **Image inputs** to `designer.render` (`inputs`, `--set-entry`) already shipped in phase 1; the real route below
  proves them on Painter's generators.
- **`designer.blend_maps`**: two map sets mixed by a greyscale mask, the under set where it is black and the over set
  where it is white (`strength`, `invert`); the normal map is mixed as vectors and renormalised; a map only the under
  set has is kept; every map must be the mask's size. It runs in Studio on the CPU, not in a Designer process: no
  sandbox is needed for a process that does not exist, its reads and writes are held to the project's `art/` folder
  like every other Designer tool, and it is `Never` during a show (seconds of CPU). It writes
  `art/src/designer/<name>.recipe.json` like a render.
- **Route 3** ("Painter-lite"): bake AO, curvature, world normals and position; render a generator
  (`mg_metal_edge_wear`, `mg_dirt`, `mg_dripping_rust`) with them as inputs and `maps: ["output"]`; render the clean
  and the worn material at the same size; blend. The skills teach it, and teach that maps for a model already in the
  scene go back to the orchestrator as paths for `material.set_textures` (the art role does not have that tool), while
  a new model still gets its material in Blender.

Proof: `test_designer_lane.cpp` (a 64 px bake is 64 px; the two new bakes without the high-poly option;
`designer.blend_maps` pixel by pixel, half strength with a unit-length normal, inverted, and its refusals: a size
unlike the mask's, a path outside the project, an unknown map). Each failed before the change. The hidden
`[.substance-designer]` case runs route 3 on the real tools: a generated sphere baked at 256 px, Painter's
`mg_metal_edge_wear` driven by the bakes, polished and rusty metal blended by its mask, the result unlike either.

## Amendment (2026-12-20): phase 2b, graphs the art agent writes

The owner approved D11: the art agent may author its own Substance 3D Designer graphs. It does so only when no library
material fits (the skills say so; rendering a library material stays the first choice).

- **Designer's own docs, read in place.** `designer.search_docs` and `designer.read_doc` search and read what Designer
  installs in its bundle's `Contents/Resources`: the `.sbs` format reference (`documentation/sbs_reference.md`), the
  Python API (`documentation/pythonapi/html`, as text), the Python samples (`python/samples`), the material templates
  (`templates`) and the library graphs (`packages`, searched by name, graph identifiers and first description, read
  whole on request; icon data left out of a template or graph page). Studio reads them itself, as `houdini.search_docs`
  reads Houdini's: no process, no network, nothing copied into the project or the repository. They are read-only and
  Safe during a show, and need no open project.
- **`designer.cook` takes a graph written through the call.** The art role has no Write tool (ADR-3086), so the graph
  arrives as `name` and `xml`; Studio keeps it as `art/src/designer/<name>.sbs`, the source (ADR-3091's source-files
  rule), and compiles it to `art/materials/<name>/<name>.sbsar`. `sbs` still names an existing graph, now only under
  `art/src` (it took any project path before).
- **Checked before any process.** Well-formed XML (a small strict reader in Studio: no DOCTYPE, so no entity is ever
  expanded or fetched), one `<package>` root, at most 2 MB, and every file the graph names (a dependency's `filename`,
  a resource's `filepath`, any `file:` value) is one of Designer's packages (`sbs://`), the package itself (`?himself`)
  or a file inside the project; never a `..` step, another URL scheme, or an absolute path outside the project. The
  refusal names the line. The Designer sandbox is unchanged: the cooker could not read outside the project and
  Designer's bundle anyway; the check gives the agent a clear answer before a process starts.
- **A failed compile is one short line.** Measured on Designer 16.1.2: the cooker prints a reader error with
  `(line=L, column=C)` and then four lines it prints after every failure; a connection to a node the graph lacks prints
  `[ERROR][Cooker]Compositing: Unknown filter entry UID` and still exits 0 with an `.sbsar`; a missing package names
  the bundle's full path. Studio keeps the error lines and their continuations, drops the tool prefixes and the
  generic lines, writes paths relative to the project (Designer's packages folder as `sbs://`), shows at most three
  problems of 160 characters, and (at first) treated any `[ERROR]` line as a failed compile, removing the material it wrote; the last amendment below replaces that with a check of the material.

Proof: `tests/unit/test_designer_lane.cpp` (the reader and the reference rules with their lines, the measured cooker
texts tidied, HTML to text, the tool table); `tests/integration/test_designer_lane.cpp` against the sandbox with the
stand-in, whose cooker now reads the `.sbs` XML (graphs, settings by type code, outputs by usage) and fails with the
real cooker's words: docs searched and read over a docs folder in the fake bundle with no process run; a written graph
kept, compiled, then read by `designer.info` and rendered; both failure kinds short; every refusal (escapes, outside
art/src, references outside, oversize, malformed, DOCTYPE, wrong root) with nothing run or written. Each failed before
the change. The hidden `[.substance-designer]` case writes two graphs from the reference (a colour setting into a
uniform node; Designer's `clouds_1` as a node behind an exposed setting), compiles them with the real cooker, renders
them with the real renderer on the CPU (the colour reaches the pixels; the setting changes the height map), checks the
three real failures read short, and deletes everything it made.

## Amendment (2026-12-20): a cooker error is not a failed compile; what the material does is
The owner asked whether an error can be accepted when the material still works, and to take any valid work. Measured on
Designer 16.1.2 (a catalogue of 20 real error cases, in the review notes `07-cook-errors.md`):

- Most real mistakes already fail by themselves, with a non-zero exit and no `.sbsar` (an unknown filter, a bad value, a
  missing package, a type mismatch, a graph with no outputs). Studio fails those as before.
- The cooker exits 0, writes an `.sbsar` and prints an `[ERROR]` for a connection to a node that is not there. What the
  material then does depends on where the connection was: in the node that feeds an output, that output is wired to
  nothing and renders as transparent black (RGBA, every channel zero; a real black map is opaque) and, when it was the
  graph's only output, the graph's settings vanish from the material; in a node that feeds nothing, the material is
  complete and renders correctly. A missing output bridge writes a package `sbsrender` calls invalid. The error text
  names no graph or node, so it cannot be attributed; a render can.
- A setting that is simply unused is dropped from the material with no message at all, so "a declared setting is missing"
  is not a sign of damage.

The rule: when the cooker exits 0 with an `.sbsar` and prints `[ERROR]` or `[WARNING]` lines (a library node asked for an
output it lacks only warns, and renders blank), Studio asks the material itself.
`sbsrender info` must read it, and each graph is rendered at 16 x 16 on the CPU in the same sandbox; a graph is working
when every output it lists comes back as an image that is not the wired-to-nothing placeholder. A graph the cooker left
out of the material counts as broken. If every graph works, the material is kept and the error lines come back as
`warnings`. If some work, Studio compiles a copy of the source without the broken graphs (beside the source, deleted
after; the agent's source is untouched), checks that copy the same way, keeps it and returns `graphs` (kept) and
`droppedGraphs` (name and what was wrong). If none works, or the checks fail, the material is removed and the call fails
with the cooker's short error plus what was wrong. A clean compile has no extra renders. Unused graph inputs that Designer drops silently are not looked for, and a graph that
renders opaque black because a setting name did not match is kept with its warning (black is a legal map).

Proof: the stand-in cooker now loses an output the way the real one does (a blank RGBA output, settings dropped when all
outputs are lost, a connection in an unrelated node harmless); the integration case "designer.cook keeps what works when
the cooker prints an error" covers error-but-valid kept with a warning, a lost only output failing, a two-graph package
kept either way round with the dropped graph named and the material rendering, both graphs lost failing, and a clean
compile with no warnings; it failed against the old rule (an error removed the material). The hidden real case repeats
them with the real cooker and renderer.

