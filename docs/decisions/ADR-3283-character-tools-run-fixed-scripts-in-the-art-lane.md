# ADR-3283: Character tools run fixed scripts in the art lane

Status: accepted

## Context

A performance (ADR-3282) needs Blender: a control skeleton, a solver, an exporter. The art lane already runs Blender in a
sandbox with limits on folders, network, processes and time (ADR-3155, ADR-3194).

## Decision

`character.inspect`, `motion.add`, `performance.build`, `performance.look`, `performance.check`, `performance.publish` and
`performance.actor` are art-lane tools. `check` and `actor` run in Studio and start nothing. The others run one job each through the
lane's own `blender.run`, so its sandbox, limits, single queue and show cut-off apply unchanged.

- The Python is Studio's (`src/ai/character_motion`), compiled into the binary. The agent's text goes along as base64 JSON; no
  name can become code.
- A path is resolved and must be a plain file of a known kind inside the project. A name is letters, digits, - and _.
- Each job writes into a new folder that Studio holds open. Studio reads the answer through no link, and refuses it when anything
  on the way was exchanged. Files under art/ can be written by any run, so every record is checked again when it is read.
- A take is a new folder, `take-NNN`; none is overwritten. A character's model and a motion's file are known by their hash.
- A motion needs a source, a licence and a credit. They follow it into the published record.
- `performance.publish` refuses a take with findings unless each is named in `accept`, and compares every clip of the finished file,
  the character's own included, joint by joint with where it came from.
- `performance.actor` only reads, and is open to the engine agent and the assistant too, since they change the scene.

## Consequences

The measurements compare a take with notes the same run wrote. An agent could forge both with `blender.run`; that harms only its own
project's acting, and nothing trusts the notes with a path or a name.

## Tests

`tests/unit/test_character_lane.cpp` (a stand-in for Blender that lies), `tests/integration/test_character_lane.cpp` (the real one, on
made-up bodies; hidden, needs Blender).
