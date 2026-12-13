# ADR-2697: Escape closes the popup it was pressed in, and only that one

Status: accepted

## Context

The Studio E2E suite found two Escape defects, and a per-frame trace of ImGui's popup state confirmed both.

- In Go to (the command palette), the search field is focused when the palette opens. The first Escape only took
  focus out of the field, so a person had to press Escape twice to close the palette.
- With Settings opened over the New Project sheet, one Escape closed both. The kit's dialog key handling checked
  `IsWindowFocused(RootAndChildWindows)`, which by default also counts popups opened from the window. So the sheet
  underneath took the same Escape as Cancel.

## Decision

The palette closes itself on Escape before its field can take the key. `kit::dialogHasKeys` asks
`IsWindowFocused(RootAndChildWindows | NoPopupHierarchy)`, so a dialog answers keys only when it is the dialog in
front. The regression tests are `nav.palette-escape` and `regress.settings-over-new-project`.
