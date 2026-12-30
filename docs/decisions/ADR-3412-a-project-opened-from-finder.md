# ADR-3412: A project opened from Finder

Status: accepted

## Context

macOS hands a double clicked document to the app that owns it, running or not. SDL reports it as a file dropped on no window (window id 0), and AV Gen gave dropped files only to the window they named, so the
request was lost. A file dropped while the shaders compiled at start-up was read and thrown away. A drop on the window did arrive, but went round the gate that File > Open has: it could replace the project
of a running show.

## Decision

- A file that names no window belongs to the main window, the first one made.
- What arrives while AV Gen starts is kept, and opened when Studio knows what is open.
- A project handed to the app, by Finder, the Dock icon or a drop, goes the way File > Open goes: the same gates, the same question about unsaved changes, the same sheet when it does not open. What is refused
  (a show, Perform, an agent at work, a take playing, another project being opened) is said in a toast and not kept for later: a project that opens by itself when a show ends is a surprise.
- The project that is already open comes to the front. It is not read again: that would drop the unsaved work in it.
- macOS also takes unknown words on the command line for files to open. That is turned off for the run: the command line is AV Gen's own.

## Consequences

- A second project handed over in one go is refused by name. AV Gen has one project open at a time.
- Files that are not projects are treated as before.
