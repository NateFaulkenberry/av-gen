# ADR-2670: a click on the picture is seen

Status: accepted

## Context

The owner, 13 Dec: adding notes in Create's review panel was completely broken. The panel said "click to pin a note", but a click on the picture did nothing.

The viewer's stage is an `InvisibleButton` (left, right and middle buttons), so ImGui makes it the active item on the frame it is pressed. Later in the same frame the notes overlay (`NotesController::drawViewerPane`) asked `ImGui::IsWindowHovered()` whether the pointer was on the picture. Without `ImGuiHoveredFlags_AllowWhenBlockedByActiveItem`, ImGui answers false while any item is active. So the note gesture never saw the press, and a click on a pin never selected it, because the overlay's hit-testing was switched off by the same answer. A double-click to edit failed for the same reason.

ADR-2650's tests and captures added notes through `scriptPaneGesture` and `scriptOpenField`, which open the field directly. No test drove a real mouse, so nothing could disagree with the defect.

## Decision

- `ViewerPane` carries `hovered`: the stage item's own hover (`IsItemHovered()` right after the button), which stays true for the active item itself. The notes overlay uses it in place of `IsWindowHovered()` for the gesture and for hit-testing the pins.
- A new test drives real ImGui input (`AddMousePosEvent`, `AddMouseButtonEvent`, `AddInputCharactersUTF8`, `AddKeyEvent`, one event per frame) through the real `ResultViewer` and `NotesController` in a headless context: `tests/rendering/test_ui_review_panel_input.cpp`, tag `[real-input]`. It covers these gestures:
  - press and release pins;
  - press, drag and release boxes;
  - typing and Enter add the note;
  - a click on a pin selects it, and a double-click edits it;
  - a right-drag pans and never marks;
  - Time note opens its field, and Enter adds it;
  - the viewport's Note mode pins and boxes.
- The test fails on main 5c9432e10 and passes with the fix.

The viewport's Note mode was not broken: its canvas is an `Image`, not a button, so nothing is active on the press.

## Consequences

A surface that draws over a button's rectangle must ask the button whether it is hovered, not the window. A gesture test drives the mouse the way a person does; a script hook is not evidence that a click works.
