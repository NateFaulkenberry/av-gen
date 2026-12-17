# ADR-2898: In Inspect, Cmd + left-drag turns the camera in place

Status: accepted

## Context

Turning the free camera in place was the right button's drag, which a trackpad has no comfortable way to make.

## Decision

In Inspect, a left press with Cmd (and without Alt) starts the same Look gesture as the right button. It acts on motion only, so a Cmd-click that never travels does nothing, as before (nothing is bound to it), and the clean view still selects nothing. Shift stays selection: click adds, drag draws the additive box. Right-drag, Alt-drag orbit, Alt+Shift-drag pan and middle-drag pan are unchanged, as are the Advanced viewports. The keys line reads "Cmd/right-drag look". `inspect.cmd-drag-looks` (with and without the clean view), `inspect.cmd-click-does-nothing`, `inspect.right-drag-still-looks`, `inspect.plain-drag-box-selects` and `inspect.advanced-right-drag-looks` send real SDL events.
