# ADR-2696: each UI frame is laid out at the size of the surface it is drawn into

Status: accepted

## Context

The main loop configures the swapchain at the top of the frame. A resize that arrives in the late event poll is
picked up on the next frame. ImGui's platform backend, though, read the window's size as it was at that moment, so
for one frame the UI was laid out for the new, larger window and then drawn into the old, smaller swapchain image.

That frame's UI pass set scissor rects outside the image, so WebGPU rejected the command buffer. The validation
errors it raised were then charged to whatever counted GPU errors next. Usually that was the start of a Render job,
which then refused to run ("renderer initialisation raised 4 GPU error(s)"). So a person who made the window larger
and then smaller again could not render. The Studio E2E suite found this when it ran its large-window layout tests
before its render test.

## Decision

`ImGuiLayer::newFrame` sets `io.DisplaySize` from the configured surface, divided by the framebuffer scale. A frame
is always laid out for the image it is drawn into, and the window's new size takes effect on the next frame, when
the surface is reconfigured. The regression test is `regress.resize-larger-and-back`. The layout tests also fail on
any error logged.

The UI pass's target and the `--capture-ui` / E2E read-back take the same size: the swapchain image's own, not the
window's. A capture taken on the frame a resize arrived had copied the window's new size out of the old image.
