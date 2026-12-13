# ADR-2661: a dialog opened from a dialog is nested on top of it

Status: accepted

## Context

The owner, 2026-12-13: "if I click 'change in settings' in new project dialog the settings dialog opens under and cannot be changed." Two causes:

1. The New Project sheet is an ImGui popup modal. ImGui gives input only to windows inside the modal's begin stack (`IsWindowWithinBeginStackOf`, imgui.cpp `UpdateHoveredWindowAndCaptureFlags`); Settings was the shell's own window, drawn elsewhere in the frame, so it sat behind the modal's dim and took no clicks.
2. Home called `BringWindowToDisplayFront` on itself every frame no popup was open, so a floating window opened on Home (Settings) went behind the page as soon as the sheet closed.

## Decision

- `kit::ModalPolicy` gains `nest(id, draw)` / `unnest(id)` / `drawNested()`. A dialog opened while another is up registers its draw function; `kit::endDialog` (the one way every sheet ends) runs the nested draws inside the open dialog's scope, so ImGui stacks the nested popup on top and routes input to it. `release` of the open dialog drops what was nested over it.
- Settings: `StudioShell::openSettings` remembers whether a modal was up. If so, Settings is drawn as a nested popup modal over it (same panel, 640 x 560, Escape or its close box closes only Settings); otherwise it is the shell's window as before, and it takes focus when it appears.
- Home brings itself to the front only on the frame it appears.
- Every app-modal now goes through `kit::beginDialog`/`endDialog` (the project sheets, Go Live, the rides question, the MIDI reset, the director's cut), so any of them can host a nested dialog.

The audit of other dialog-from-dialog paths (AUDIT.md, "Overlays and z-order") found the native choosers (folder, file) are OS panels above the app, the failure sheet's Open Another closes first, and Save a Copy is inline in the question sheet. New Project no longer links to Settings at all (ADR-2660), but the policy is general.

## Consequences

A unit test covers nesting (refused with nothing open, replaced not doubled, dropped on release, never over itself). The capture `new-project-settings` (sheet, then Settings opened from it) is the before/after evidence.
