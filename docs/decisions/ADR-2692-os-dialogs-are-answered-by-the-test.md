# ADR-2692: OS dialogs are answered by the test, through the same delivery path

Status: accepted

## Context

New Project's location, Open..., import and the render folder use the native choosers. A script cannot click in an OS
sheet. Bug 2 of 2026-12-13 (a project outside Desktop/Downloads refused to open) lives exactly on the path from a
chosen file to the grant and the open.

## Decision

`platform::Window::scriptedDialog`: when set, open, save and folder dialogs call it instead of the OS. The answer
(empty = Cancel) goes through the same `dialogCallback`, user event and `pumpEvents` delivery as a person's choice, on
a later frame. Everything after the choice is real: the grant, the open, the error sheet. The E2E driver sets it, and
a test queues answers with `answerNextDialog(path)`. Unset in a person's Studio.

## Consequences

The OS panel itself is not tested; it is Apple's. What Studio does with a choice is.
