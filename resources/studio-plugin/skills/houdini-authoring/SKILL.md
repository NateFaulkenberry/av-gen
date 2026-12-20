---
name: houdini-authoring
description: How to drive Houdini through houdini.run - the sandbox, the helpers Studio provides (avgen_export_obj, avgen_export_glb, avgen_preview), looking up nodes and parameters, recipes for procedural geometry, and the traps. Read before the first houdini.run.
---

# Houdini through houdini.run

Marker: AVGEN-SKILL houdini-authoring

## What a run is

`houdini.run` runs your script in a Houdini with no window (`hython`, Python 3 with `hou` imported). **Your runs share
one Houdini**: the scene, and the variables your scripts define, last from one run to the next while you work on the
request. Build a network over several short runs, and check it between them (`node.geometry()`, `node.errors()`).

- The result's `session.started` is true when the run began in a new, empty Houdini: your first run, a run with
  `fresh: true`, or the run after one that was stopped (past its time, cut off by a show) or after Houdini quit. Then
  nothing you built earlier is there: rebuild it, or load the kept scene with `hipFile`.
- `hipFile` loads a `.hip*` under the project, replacing the current scene.
- When your work on the request ends, Houdini ends too. The next request starts empty, so everything worth keeping must
  be in files (the kept source below, `art/work`, `art/out`).

Studio runs it inside a sandbox:

- It may write only under the project's `art/` folder, and read the project.
- No network. No GPU, so **OpenCL nodes fail**: Vellum solvers, OpenCL options on Pyro and other solvers, Copernicus,
  heightfield erosion. This Mac has no CPU OpenCL device either. Use CPU solvers and SOP tools.
- A run is stopped after 5 minutes unless you ask for more with `timeoutSeconds` (at most 900). Keep runs short.
- A run is cut off if a show starts. Do not retry it; say so.

**The asset's source is always kept.** Pass `asset: "<asset>"` (or let the files the run wrote into `art/out` or
`art/work/<asset>/` name it). After a run that finished, Studio keeps the script as `art/src/houdini/<asset>.py`, the
source of truth, and the scene Houdini saved at the end beside it, as `<asset>.hipnc` (`.hiplc` on Indie, `.hip` on a
full licence). The result's `source` names both. The `.py` holds that one run's script, so when you built the asset
over several runs, the saved scene is its full source. To revise the asset, open the scene with `hipFile`, or run the
script again.

## What the script has

`hou`, and:

- `AVGEN_ART`, `AVGEN_OUT` (`art/out`), `AVGEN_WORK` (`art/work`), `AVGEN_PREVIEW`, `AVGEN_SRC`;
- `AVGEN_CAPABILITIES`: `licence`, `gltfExport`, `objExport`, `watermarkedRenders`;
- `avgen_export_obj(node, asset)`: a SOP's geometry to `art/work/<asset>/<asset>.obj` plus `handoff.json`. Geometry,
  normals and UVs only: no materials. Finish it in Blender (see the art-apps skill);
- `avgen_export_glb(node, asset)`: the glTF ROP to `art/out/<asset>.glb`, with no Draco. **Refuses on an Apprentice
  licence**;
- `avgen_preview(node, asset, size=384, samples=16)`: a Karma CPU render framed on the geometry, into
  `art/preview/<asset>_houdini.png` (at most 512 px);
- assign a JSON-serialisable dict to `result` to return data (counts, bounds, paths).

The result also lists `produced` (the files the run wrote), `source` (the script and scene kept in
`art/src/houdini/`), `capabilities` and the end of the log.

## Look it up, never guess

- `houdini.search_docs` searches the installation's own help: `hom` (the `hou` API), `nodes` (every node), `vex`, `io`.
  `houdini.read_doc` reads a page such as `nodes/sop/scatter` or `hom/hou/Geometry`.
- Node type names are the internal ones (`#internal:` on a node page): `sphere`, `box`, `grid`, `mountain`, `scatter`,
  `copytopoints`, `polyextrude`, `divide`, `attribwrangle`.
- **Parameter names:** in the script, list them before setting them:
  `[p.name() for p in node.parms()]`. Then use `node.parm("name").set(v)` or
  `node.parmTuple("t").set((x, y, z))`. A wrong name returns `None`, and `.set` on it fails.
- After building a network: set the display and render flags on the last node, and read
  `node.geometry()` (`len(geo.prims())`, `geo.boundingBox()`) to check the result before exporting.
  `node.errors()` explains a node that failed to cook.

## Recipes

```python
geo = hou.node("/obj").createNode("geo", "rocks")
base = geo.createNode("sphere"); base.parm("type").set(2)              # polygon sphere
rough = geo.createNode("mountain"); rough.setInput(0, base)             # noise displacement
tri = geo.createNode("divide"); tri.setInput(0, rough)                  # triangles for the engine
tri.setDisplayFlag(True); tri.setRenderFlag(True)
bb = tri.geometry().boundingBox()
result = {"obj": avgen_export_obj(tri, "rock"), "preview": avgen_preview(tri, "rock"),
          "size": list(bb.sizevec())}
```

- **Variations:** loop over seeds and export each as its own asset (`rock_01` ... `rock_10`).
- **Scatter a set:** `scatter` points on a surface, then `copytopoints` with **pack off**, so the copies are real
  geometry. The engine does not instance from a GLB, so keep counts modest (a few thousand triangles per copy, tens of
  copies).
- **Real units:** metres, Y up. Scale in Houdini, not later.
- **Triangles:** end with `divide` (or `triangulate2d` for flat shapes). Unpack packed primitives (`unpack`) before
  exporting.
- **Fracture:** `voronoifracture` on a solid with scattered points, then pull the pieces apart.

## Traps

- Apprentice exports OBJ, not glTF: always go OBJ, then Blender, then GLB.
- The OBJ carries no materials. Name materials in Blender, plain and unique, one per surface type.
- No GPU: OpenCL nodes stop with OpenCL errors in the log. Choose another node.
- A run that writes nothing under `art/out` or `art/work` produced nothing for the next step. Check `produced`.
