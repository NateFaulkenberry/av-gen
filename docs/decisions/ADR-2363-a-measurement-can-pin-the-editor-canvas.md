# ADR-2363: a measurement can pin the editor canvas to an exact size

- Status: Accepted
- Date: 2026-11-30
- Programme: Studio UI overhaul (114), for the parallel engine programme's Draft acceptance harness (115)

## Context

The editor renders the world at the size of its canvas: the window's work area, minus the shell's bars and the
docked regions of the workspace on show. Since the Studio shell (ADR-2293) the layout lives in `editor-layout.json`,
with region widths that a size-class plan clamps, so seeding a layout no longer produces a known canvas.

115's Draft harness measures the editor at fixed canvases (3600x1914, 1920x1080). Its last run landed at 2186x1320,
3456x2102 and 5120x2754, and one window opened on the other display. None of the existing levers pins the size:
- `--size` sets the window;
- `--preview-mode outputFrame` fits the output frame inside the canvas;
- `--canvas-scale` is a fraction of whatever the canvas turns out to be.

## Decision

`--canvas-size <w>x<h>` pins the canvas's render target to exactly that many pixels, whatever the window, the
layout, the render scale or the output frame.

- **Display.** The panel letterboxes the picture into the canvas at the pinned aspect, through the output preview's
  own placement (`fitOutputFrame`, ADR-246). Every coordinate conversion therefore divides by the frame that was
  drawn, and a click still resolves to its pixel.
- **Window placement.** A run with `--canvas-size` or `--size` opens on the main display, so a window restored on
  another screen cannot change the scale it is measured at.
- **The log line.** The run's final `phase2: final canvas` line reports:
  - the render target's actual size;
  - whether it was pinned;
  - the window's pixel size;
  - the display it is on (index, name, main or not, scale).

  A harness can then mark any arm whose canvas, window or display differs from what it asked for as invalid.
- **Precedence.** Projection still sizes its own render (ADR-1026). A pinned canvas is an editor measurement, not
  an output.

## Consequences

- No layout seeding is needed for a measurement, and the result does not depend on the person's preferences.
- The pinned picture can be larger than the canvas. It is shown scaled to fit; it is never cropped.
