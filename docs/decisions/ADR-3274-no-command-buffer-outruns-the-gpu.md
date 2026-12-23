# ADR-3274: a render answers for its own GPU errors, and no command buffer outruns the GPU

Status: accepted (2026-12-23), fix/gpu-big-frames

Builds on ADR-2131 and ADR-2700 (every buffer is proved), ADR-2701 (what a discarded buffer costs), ADR-2710 (the cloud
march is cut to a time), ADR-3060 and ADR-3061 (the live editor splits and checks its frames).

## Context

Two failures on one day in Studio, on a project with no clouds.

1. macOS discarded one buffer of the window's own frame ("Impacting Interactivity"), ten seconds into a profile running
   in a process of its own. The window went on drawing and nothing after it was ignored, yet every render of that
   session failed at start, down to 320x180: `SceneRenderer::initTail` failed when the device's lifetime error count was
   above zero, and the window's frame had put it at one. The sky's lighting build and the render job's completion made
   the same comparison.

## Decision

1. `gpu::ErrorWindow` (`gpu/error_tally.hpp`) is the errors raised since a piece of work began. Renderer init, the sky
   build and the render job each open one; none compares the lifetime count with zero. A window frame that did not run
   is counted apart (`ErrorTally::windowAborts`): it stays in the run's total and its exit code, and no render beside it
   fails for it. A test reads the sources and holds the rule; the exit codes of whole-process runs are the exceptions.
