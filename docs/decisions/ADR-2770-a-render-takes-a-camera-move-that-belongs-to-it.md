# ADR-2770: a render takes a camera move that belongs to that render alone

Status: accepted (2026-12-14), ai/114-render-camera-moves

Builds on ADR-2206 and ADR-2231 (a render's camera: shot, viewport, an authored camera or a fixed pose, pinned through the
composition's viewport view), ADR-391 (that viewport view), ADR-091 (an offline render is a pure function of the clock).

## Context

The owner asked the assistant for a 20 s video of the camera circling a tree. The render request could say "this fixed pose"
or "this authored camera" but not "this move", so the assistant set the project parameter `camera/orbitSpeed` (0.31416, one
lap per 20 s, pivot [0, 4.2, 0]) and rendered with `camera.source: shot`. The clip was right; the project now orbited in
every view, and the reply never said so. A render's camera move was written into the project because the render request had
no place for it.

## Decision

1. `render.start` and `render.capture` take `camera: {move: {...}}`. A move is one of
   - `{type: "orbit", pivot, distance, height?, startAngleDegrees?, degrees? | laps?, direction?, fovDegrees?}`: the eye
     circles `pivot` at `distance` (horizontal radius) and `height` above it, always looking at it. Angle 0 is the pivot's
     +Z side (where the default camera stands); the sweep (default 360 degrees, counter-clockwise seen from above) is spread
     over the render's own duration, so a 20 s render of one lap is one lap in 20 s and loops seamlessly (the end is
     exclusive).
   - `{type: "path", keys: [{time, eye, aim, fovDegrees?}], interpolation?}`: eye, aim and field of view keyed at seconds
     from the render's first frame, held before the first key and after the last, linear or smooth (a uniform Catmull-Rom
     through the keys; default smooth).
2. It is `scene::CameraMove` (`scene/camera_move.{hpp,cpp}`): a pure function from (move, seconds into the render, the
   render's duration) to a `scene::CameraPose`, the value the editor viewpoint and an authored rig already evaluate to. No
   second camera system: `RenderCamera` gains `Kind::Move`, and `Engine::pinCamera` pins the editor viewpoint exactly as it
   does for a Pose, then `Engine::updateImpl` sets that viewpoint's pose for each frame before the composition draws (the
   warm-up, the history frames, a seek's replay and the range all pass through it, so the move is the same on every one).
3. The render runs on a fresh engine loaded from a snapshot of the session's project (ADR-2159). The move lives on that
   engine and on the request; the session's project, scene and parameters are never touched, no revision moves and nothing
   becomes unsaved.
4. Provenance: `camera` in the request, in the result and in the render's `.avgen-render.json` is `{source: "move", move:
   <the normalised move>}`. That `move` is itself a valid `camera.move` argument, so a clip is re-rendered exactly by
   submitting the manifest's request with the same range, size and fps.
5. The tool descriptions tell the model to use it for "a video of the camera circling X" and not to set camera parameters for
   a one-off clip (ADR-2771).

## Consequences

A move has no command-line spelling (`avgen --render` keeps `--camera` and `--camera-pose`); the API request carries it.
A capture has a one-frame range, so a move on `render.capture` shows the move's first pose.
