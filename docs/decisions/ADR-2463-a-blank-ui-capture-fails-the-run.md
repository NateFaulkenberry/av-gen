# ADR-2463: a blank interface capture fails the run, and a capture splits its frame (E-15)

- Status: Accepted (2026-12-10), ui/114-e15-acceptance
- Builds on ADR-2445 (an offline frame is submitted as several command buffers), ADR-2421 (the black-frame guard).
- Code: `src/gpu/readback.hpp` (`isBlankCapture`), `src/app/application.cpp` (`--capture-ui`)
- Tests: `tests/unit/test_gpu_blank_capture.cpp`

## Context

All twelve Neon Dreams interface captures of the acceptance run were fully transparent black, and the run said it had
captured them and exited 0 with "GPU errors: 0". The small-project captures beside them were fine. A live Neon Dreams frame
at the first quality tier is one command buffer of several hundred milliseconds, the same shape ADR-2445 found macOS
aborting; an aborted buffer raises no error here and everything the process submits after it is dropped, so the readback
returns zeros.

## Decision

- `--capture-ui` refuses to write a picture in which every pixel is identical or the alpha is 0 everywhere. It logs an
  error saying the GPU did not run the frame's commands, writes no file, and the process exits 9. A texture it cannot read
  or a file it cannot write now also exit 9 (they only logged before).
- A `--capture-ui` run submits its frame in several command buffers (ADR-2445's split), so a heavy scene's first frames do
  not hand the OS one buffer long enough to abort.

## Consequences

- A blank capture is a failed run, never a result. Live frames outside a capture run are unchanged.
