# ADR-2691: the suite owns the pointer and keyboard while it runs

Status: accepted

## Context

A scripted click must land where the script put it, on a machine the owner may be using. The SDL3 backend rewrites
`io.MousePos` from the OS cursor every frame the window is focused and no button is held (`ui_script.cpp` works
around it by warping the real cursor, which moves the owner's mouse). And a real key or click arriving mid-test makes
the run say something false.

## Decision

- Input enters where the OS's does: `Application::handleInputEvent` with a synthesised SDL event (motion, button,
  key, text). The shell's shortcuts, the viewport's pointer routing and the ImGui backend all see it as they see a
  device's.
- While the suite runs, `handleInputEvent` drops the device's mouse, keyboard and text events. Only the suite's own,
  fed while `Driver::injecting()`, get through.
- `ImGuiLayer::afterBackendFrame` runs between the backend's NewFrame and `ImGui::NewFrame`. The driver re-asserts its
  pointer there, after the backend's OS-cursor write, so the scripted position wins and the cursor is never warped.
- One gesture is spread over frames: move, then down, then up, each on its own frame, so trickled input is never
  merged.
- Every click checks on the way down that the hovered window and the hovered item are the ones aimed at. A modal
  backdrop, an overlay or a window on top that would take the click fails the step and names what was there.

## Consequences

The owner can keep working while a run is on screen. A test that means to click a blocked or disabled control says
so (`checkHover = false`) and then checks that nothing happened.
