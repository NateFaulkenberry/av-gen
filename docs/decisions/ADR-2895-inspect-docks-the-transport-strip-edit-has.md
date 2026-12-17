# ADR-2895: Inspect docks the transport strip Edit has

Status: accepted

## Context

Edit draws a transport strip under its viewport. Inspect had none.

## Decision

`TransportStrip` (src/ui/workspace/transport_strip.*) is the one drawing of it: play or pause, stop, a frame back and forward, the time and length, the scrub bar, loop, rate and volume; a seek goes through `sequencer.set_playhead`. Edit and Inspect both call it, on the same hooks (`TransportHooks`). Inspect docks it under the viewport; a layout saved before it existed is rebuilt once. It is a docked window, so it stays in the clean view. `inspect.transport-strip` plays, drags the scrub bar and changes the rate with the pointer, in the clean view.
