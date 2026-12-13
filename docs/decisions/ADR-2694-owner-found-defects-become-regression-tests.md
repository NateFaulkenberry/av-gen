# ADR-2694: defects the owner finds by hand become E2E regression tests

Status: accepted

## Context

Five defects of 2026-12-13 got past every gate: notes could not be pinned by clicking the Create viewer; a project
outside Desktop/Downloads would not open; Inspect's "This project" filtered the first 200 of ~2,000 assets; Render was
cluttered and narrow form rows clipped; Settings opened under New Project.

## Decision

Each is a test in the `regress` category, done as the owner did it, through the pointer, and checked against the
state that should follow. A fix that is in flight on another branch is marked `knownDefect(<branch>)` until it
merges. From now on, a defect found by hand gets a regress test in the same change as its fix.
