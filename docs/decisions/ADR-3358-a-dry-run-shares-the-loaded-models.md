# ADR-3358: A dry run shares the loaded models

## Context

A dry run of a scene edit, and a check of scene content, build the scene on a private engine. That engine started with no
models, so it read every glTF file again and decoded every picture in it, while the open project held the same ones in
memory. On the largest example that was about 40% of the time (1.9 s, 1.1 s without it), on the thread that draws the window.

## Decision

The private engine takes the open project's loaded models before it reads the scene, the way a background open hands
over its own (ADR-3072). They are shared, not copied, and are never written to once loaded. A reload puts a new object in
the registry that asked for it; whoever holds the old one keeps it until they are done.

## Consequences

A model that changed or went away on disk since the project opened is predicted as the open project has it. That is what
the edit itself would do, so the prediction is closer to it than before. A file that is not there is still in the findings.

The rest of the time (scattering, the walking map, the terrain) stays where it is.
