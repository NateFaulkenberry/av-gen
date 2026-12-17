# ADR-2872: Create attaches files by copying them into the project

Status: accepted

## Context

The orchestrator may read only inside the open project (`Read(<project>/**)`, one `--add-dir`). A reference image, a
document or an extra model the person wants to hand it sat outside, and the Attach button in the composer was disabled.

## Decision

Attach (a multi-select file picker) and a file dropped on the window while Create shows a project with a folder put
files inside the project; the boundary is not widened. A model (.glb, .gltf) goes through `asset.import` into
`assets/models/`; a sound goes through `audio.import_stem` into `audio/` (a stem, so attaching never replaces the
music); everything else is copied, bytes and never a link, into `references/` under a safe name, `-2`, `-3` on a
collision. Each file shows as a chip with an x until Send; the x removes a `references/` copy the chip made. Send adds
one line, `Attached: references/moodboard.png, assets/models/ship.glb`, to the message (so the thread shows it too), and
the orchestrator reads those paths itself. A project with no folder gates the button: "Save the project first".
`regress.create-attach` clicks Attach, drops a file, removes a chip and sends through the fake `claude`.
