# ADR-2424: The Perform output preview: a GPU downscale, under a 0.2 ms budget

- Status: Superseded by ADR-3343. Accepted (2026-12-08), ui/114-f4-preview (Studio UI overhaul plan Phase F, piece F-4). The look awaits the owner's
  approval before merge.
- Builds on ADR-2416 (the Perform screen: the body had an empty area under the monitor) and ADR-2407 (the monitor). Risk RF2 of
  the plan: "the output preview costs frames".
- Code: `app/perform_preview.*` (the GPU half), `ui/studio/perform_preview.*` (the budget, the decision, the sizes),
  `rendering/output_mapper.*` (`draw` takes optional pass timestamps), `ui/workspace/perform_workspace.*` (`drawPreview`),
  `app/application.cpp` (`performPreviewView`, `servicePerformPreview`).
- Tests: `tests/unit/test_ui_perform_preview.cpp`, `tests/rendering/test_perform_preview_gpu.cpp`.

## Decision

1. **What it is.** Under the monitor, Perform shows a small copy of the live target: a texture of at most 640x360 in the target's
   aspect, drawn with `ImGui::Image` at the width the column allows. It is made by the output mapper's plain-blit fast path (one
   render pass, bilinear), from the target into the small texture. That is a GPU-side downscale; **nothing is read back** to the
   CPU on the show path, and ImGui samples the small texture, never the target.
2. **When.** The copy is refreshed on every second frame (30 Hz at 60 fps), in its own command buffer submitted right after the
   frame's own, so it copies the finished frame and the picture on screen is one frame behind. It runs only while Perform is the
   workspace on screen; leaving Perform frees the texture, and the next show starts from nothing.
3. **The budget is 0.2 ms per refresh**: the CPU time to encode, finish and submit, plus the pass's GPU time when the pass is
   timed. The cost of the last 60 refreshes is kept (`PreviewBudget`). When a full window's median is over 0.2 ms the preview is
   switched off **for the rest of the show**, latched so a struggling show never sees it flap, and Perform says
   "preview off: it went over its 0.2 ms budget, so the show keeps the time". One slow refresh does not trip it. A new show
   resets it.
4. **An output wins.** With any output window open (the picture is on that output) the preview does not run at all, at no cost,
   and Perform says "picture is on output N" (N is the first open output's place in the project's list). This outranks the
   over-budget message.
5. **GPU timing is for measuring, not for the show.** Timing the pass reads a timestamp buffer back, so in the show the budget
   is judged on the CPU cost alone (the pass is a three-vertex draw into 640x360; the GPU cost is bounded by the test below).
   `AVGEN_PERFORM_PREVIEW_TIMING=1` times the pass on the GPU and, after 600 frames in Perform, logs the median, p99 and max of
   the CPU, the GPU and the total cost, and of the frame interval; in that mode the budget never latches. 
   `AVGEN_PERFORM_PREVIEW_OFF=1` skips the refresh, to give the same run's frame interval without the preview.
6. **The picture is a monitor, not a proof.** A single bilinear tap down from 1920x1080 aliases fine detail. That is the price of
   0.2 ms; the audience's output is unaffected. A better filter would be a second pass and is not in this piece.

## Tests

- CPU: the budget, the latch, one hitch is not a trip, a part-filled window decides nothing; median and p99; the decision (an
  output wins, over budget refreshes nothing, the first copy is immediate, then every second frame); the sizes.
- GPU: the copy is the target (four quadrants land in four quadrants); a texture kept at the same size reports no resize; the
  cost over 600 refreshes of a 1920x1080 target, median at or under 0.2 ms (the p99 is printed); the over-budget fallback with a
  budget no refresh can meet: it latches after one full window, then nothing refreshes.

## Consequences

- Perform's body shows what the audience sees without a second window. With an output open it says where the picture is.
- The preview can be absent from a show (over budget); the show does not lose a frame for it.
- F-6 (set list) and F-8 (show setup) share `perform_workspace`; this piece touches only the body's preview area and the host's
  `preview` callback.
