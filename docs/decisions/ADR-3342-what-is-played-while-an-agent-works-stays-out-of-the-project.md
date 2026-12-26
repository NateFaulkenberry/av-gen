# ADR-3342: What is played while an agent works stays out of the project

- Status: Accepted.
- Tests: `tests/unit/test_live_tools.cpp`, tagged `[adr3342]`.

## Context

A person may play the keyboard while an agent is building their scene. MIDI and OSC wrote parameter bases, so the agent
read the played values, rollback points and undo steps could keep them, and app actions, scene switches and transport
changed the project under it.

## Decision

1. While an agent works, MIDI and OSC write a performance layer (`params::PerformanceLayer`), never a base. The frame's
   finals take the layer's values over the bases before automation and routes, so the picture still answers. Reads of the
   project, saves, rollback points, undo steps and render copies are clean without filtering. Mappings read the layer over
   the base.
2. "Works" means: Studio's task holds the writer (paused and held included), or the assistant's session has a transaction
   open or called a tool in the last 30 seconds. The sessions this applies to say so (`SessionOptions::keepsPlayingApart`);
   Studio's assistant does.
3. Newest wins on screen: a base written after a value was played (by the agent or by the person in Studio) replaces it.
4. When the agent finishes, knob, toggle and OSC positions become base values, except on parameters written meanwhile,
   where the written value stays. Keys still held are let go, and their later release writes nothing. A key held when the
   agent starts moves into the layer and the base goes back to the author's value.
5. Held back meanwhile: mapped app actions, scene switching by program change, preset recall and morph, state changes, OSC
   transport and control reset. Nothing is queued to happen later.
6. An agent's read of a signal that answers live input, and of a `modulatedValue` that holds something played, says
   "held back: live input".
7. The status bar says what is happening, and afterwards how many positions were kept and where the agent's value stayed.

A recording of a performance (ADR-3336, ADR-3338) takes its input before the layer, so it holds what was played.

## Limits

- A scene state or cue that a live signal triggers still writes bases (the run's writes keep saves clean, a tool's read
  does not).
- A macro's published signal, and a tool that looks at the live viewport, still show what is played.
- A smoothed knob gliding on a parameter while a key holds it is let go with the key.
- One base written during agent work, by anyone, keeps a knob's position on that parameter from being kept.
