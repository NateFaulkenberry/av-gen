---
name: scene-authoring
description: How to build and change an AV Gen scene through Studio's tools: nodes, assets, parameters, modulation routes, rendering a check frame. Read before structural work.
---

# Authoring a scene with AV Gen's tools

Marker: AVGEN-SKILL scene-authoring

You change the open project only through the AV Gen tools. Every tool answers an envelope: `success`, `result`,
`summary`, `warnings`, and on failure `error: {code, message, recovery}`. Branch on `error.code`, follow `recovery`, and
read `warnings`: a call can succeed and still say a route overwrites the value you just set. Your changes in one request
are one transaction, so the person undoes all of it with one step. Never begin or commit a transaction yourself.

## Look before you write

1. `scene.get_summary` (what is there), then `scene.find_nodes` (by name fragment or kind) and `scene.get_node` (one node:
   transform, asset, the parameter paths that drive it).
2. `parameter.search` finds a parameter by a fragment of its path or label. **Never guess a path.** `parameter.get`
   returns the current value, the default, and the hard and soft range a set is clamped to.
3. `signal.list` names the signals a route can read (`audio.bass`, `beat.pulse`, ...). `capability.list` says what the
   engine supports.

## Build

- **Add a model.** `asset.import` copies a glTF or GLB into the project and loads it before it succeeds; read its
  `import.warnings` (empty means the engine took everything) and `import.materialNames` and `entityNames`. Then
  `scene.create_node` with `asset` set to the returned `asset://project/...` id, plus `name`, `parent`, `position`,
  `rotationDegrees` and a uniform `scale`. It reports the node's world `bounds` in metres: check the size is what you
  meant. A node name must not already exist. `kind: group` makes an empty node to parent things to.
- **Move things.** `scene.set_node_transform`, `scene.set_parent`, `scene.set_node_visible`, `scene.delete_node`.
- **Set values.** `parameter.set` writes a base value (a number, or an array with one entry per component). If a route or
  a timeline track overwrites it every frame, the result says so.
- **Make it react.** `modulation.create` connects a signal to a parameter: `source` (from `signal.list`), `target` (a
  path from `parameter.search`), `amount` (-8 to 8; negative inverts), `op` (add, multiply, replace, min, max) and an
  optional `chain` (gain, offset, curve, clamp, threshold, attack and decay, envelope, remap). The result says whether
  the route `bound` and gives a `liveness` verdict (live, dead, hazard): a dead or hazard route needs fixing. Edit with
  `modulation.set_depth`, `modulation.set_route`, `modulation.remove`; list with `modulation.list`.
- **Camera.** `camera.set` moves the camera. `camera.get` lists the scene's cameras and
  the Auto-director's state; `camera.add`, `camera.set_rig` and `camera.remove` edit the collection. The Auto-director's cut: `camera.direct`
  makes it, and re-makes it after a settings change (`director.stale` in `camera.get`; a patch of `/autoDirector` never re-cuts
  by itself); `camera.direct_disable` hands the camera back and keeps the cut, `camera.direct_resume` puts it back unchanged,
  and `camera.direct_discard` deletes it for good, so the person is asked first. None of them is allowed during a show. Shots and markers: `sequence.add_shot`,
  `sequence.add_marker`. Keyframes: `sequencer.add_keyframe`.
- **Anything the tools do not cover** can be a `document.patch` on the scene or project document, after
  `document.get`; check with `document.validate` or `project.validate`.

## Route audio to ideas, not to everything

Drive a few macros and structural parameters, not every parameter. The backbone is `audio.rms` into an energy idea with a
slow attack and release; bass to structural scale, treble to emission, spectral centroid to hue, onsets through an
envelope to impulses, `beat.pulse` and `beat.bar` to cyclic motion. Every route is an ordinary route, so the same map
drives the live window and an offline render identically.

## Check your work

`render.capture` renders one frame of the project as it is now, unsaved edits included, to a PNG inside the project
folder. It returns a job: `job.wait` for it, then read the image. Use `view: draft` for a fast look and a small `width`
and `height`; a Draft frame is never a deliverable. A pass that looks black or empty is a finding, not a pass: report it.

## Do not

- Do not invent a tool, a parameter path or a node kind. If a tool is not in your list, you cannot do that thing: say so.
- Do not save, open, close or create a project, and do not change the performance mode: those are the person's.
- Do not retry a call a hold or a budget refused: say what was refused and finish.

Full reference: the tool catalogue (`tools/list` carries every input schema), and in the repository `docs/api/tools.md`
and `docs/authoring.md`.
