# ADR-3279: Each place is checked before the first file is written

Accepted, 2026-12-25

## Context

`PathPolicy::forWrite` refuses a path that goes through a link below a folder the session may write. Four tools checked one folder and then
wrote further down, so a link below that folder was followed and a file landed outside:

- `project.localize_assets` checked `assets/audio` and wrote to `audio/`;
- `asset.import` checked `assets/models` and wrote a model's parts into folders below it;
- `project.create` checked the project folder and wrote `assets/manifest.json`;
- `scene.create_water` checked `assets/water` and wrote its sheet to a fixed hidden name there first, which could itself be a link.

## Decision

- A tool that writes files works out every final path first, and asks `forWrite` for each (`refusedPlace`) before it makes a folder or writes a
  file. A refusal therefore leaves nothing behind, inside or outside.
- The refusal names the link, where it leads, and says that nothing was written.
- `scene.create_water` writes through `writeFileAtomic`, like every other writer; there is no staging name to plant a link at.
- A link above the folder a session may write is the person's own arrangement and works as before.

## Consequences

- A table test puts a link at each place these tools write, and at those of the renders, the shader preview and the web references, which were
  right already.
- A link below a writable folder is refused even when it leads to another place inside it, as before.
