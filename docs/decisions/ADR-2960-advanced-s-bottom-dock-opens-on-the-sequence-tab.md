# ADR-2960: Advanced's bottom dock opens on the Sequence tab

Status: accepted

## Context

Advanced's bottom dock docks its panels in registry order, so the last open one, Modulation, came to the front on a fresh layout and after View > Reset This Workspace. The owner wants Sequence there.

## Decision

When the default layout is built, the bottom node's selected tab is set to Sequence, and Sequence is also focused by name for the first few frames (docking brings the last-docked tab forward after the build). Nothing else about the layout changes. This runs only when the layout is built, so a tab the person picks later is saved with the layout and still wins. The layout format is not bumped: an existing layout keeps its saved tab until the owner uses Reset This Workspace. `layout.advanced-dock-opens-on-sequence` resets Advanced with real menu input and asserts Sequence is the front tab.
