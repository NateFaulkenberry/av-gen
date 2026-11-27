# ADR-2271: A failed open keeps the undo history

- Status: Accepted (2026-11-27), ui/114-project (Studio UI overhaul, Phase B, specialist A1; plan `114-studio-ui-overhaul/03-phase-a/PHASE-A-PLAN.md`)
- Code: `app/open_history.hpp`; `Application::openAny`

## Context

`openAny` cleared the undo history and reset the world editor before every load (ADR-092, ADR-440). The engine
guarantees that a failed open changed nothing, or (ADR-2164) left an empty untitled project in place of the old one.
So a failed open (a corrupt file, a project from a newer build) left the person exactly where they were, except that
Undo was gone (plan section 5.1, journey J5).

## Decision

`openThenClearHistory(engine, edits, open, dropDocumentState)` runs the load first. It clears the history and the
editor's document state only when the load succeeded, or when the failed load had already replaced the document
(the project generation or the scene generation moved). On a success the clear comes after the load, so the
history's base state (EditSystem's `Change::Clear`) is the document that arrived and the project is clean.

## Consequences

- After a failed open, Undo still undoes the person's last edit, and the project's dirty state is unchanged.
- Opens that do not come through `openAny` (an assistant's `project.open`) are still reset by the project-switch
  reset (ADR-1390), unchanged.

## Revisit triggers

- Studio's opens move to the operator session's `project.open` (Phase B step 2): the same rule applies to the
  Session path.
