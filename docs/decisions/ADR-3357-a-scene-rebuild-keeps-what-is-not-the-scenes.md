# ADR-3357: A scene rebuild keeps what is not the scene's

## Context

Most edits of a scene rebuild it: the parameter set is emptied, the scene registers its own again, and the engine
registers what belongs to the project (post, camera, sources, layers). The live input's Response controls
(`sonic/response/*`) were not among those. They came back with the next frame, at their defaults, after the edit had put
the saved values back. A project whose Response had been set lost it by a change of one model's file, and the next save
wrote the loss. The edit's answer listed the paths under `parametersRemoved` and `overrides.dropped`, where nobody looks.

## Decision

- The engine registers the Response controls with the rest, before any saved value or route is looked up.
- An edit names, in its own summary, every set value that went with a parameter. One the edit did not cause, because
  nothing it changed owns that parameter, is a warning too.
- A dry run reads the patched scene on a private engine, which has none of the project's sources, layers or live input.
  Each rebuild of the open scene notes which parameters it registered beside the scene's own, and those are no longer
  predicted as removed. One registered since then counts as the scene's when the patch changes what it belongs to.
- `modulation.remove` takes the route out of its timeline group, as part of the same undo step. Routes have no id: a
  second one with the same key is `~2`, so a group that names a later one follows the number down.

A test reads the list of parameters from the engine itself, so one that is added later and not registered again fails it.

## Consequences

Reading the scene a second time to compare was tried and rejected: it doubled a dry run, by 1.7 seconds on the largest
example. Group entries that already name no route stay in the files that have them.
Loading or making another scene still starts the Response controls at their defaults, as it does the macro knobs.
