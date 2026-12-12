# ADR-2522: a new project with music still lands in Create

Status: accepted

## Context

A project the person has just created lands in Create (Edit when manual-only): the project controller decides it when
the New project flow ends (`landOn`, `takeLanding`), and the application hands it to the shell as `pendingLanding`,
which the shell applies when the store's project generation moves. With music the flow ends one step after
`project.create`: the music import comes in between. `project.create` makes the project current, the generation moves,
and the shell lands it at once by the rule for an opened project (Overview). The pending landing was set a frame or more
later, after the music import, when nothing would move the generation again: it waited for the next project the person
opened, which then landed in Create instead of where it should. The J1 journey ("New project with music; land in
Create") failed at its third step against the fake Claude (ADR-2520).

## Decision

`StudioShell::landCreated(store, id)`: when the shell has already landed the current generation, it goes to `id` now;
otherwise it sets `pendingLanding` as before. The application calls it with the controller's landing.

## Consequences

A new project lands in Create whether or not it imports music, and a stale pending landing no longer moves the next
project. Covered by the journey arm's step 3 in the GPU suite (`test_demo_arms_gpu.cpp`); the shell has no unit rig
(its landing runs inside an ImGui frame).
