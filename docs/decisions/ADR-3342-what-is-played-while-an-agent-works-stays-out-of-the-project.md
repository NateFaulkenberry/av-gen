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
   Amended 28 December 2026: it says so only once a key, a knob or an OSC position was played on a parameter or a press was
   held back during this work, and it speaks of the project not changing, never of saving.

A recording of a performance (ADR-3336, ADR-3338) takes its input before the layer, so it holds what was played.

8. A scene state a live signal brings on plays in the layer too. When the agent finishes it carries on as the piece's own
   writes do, saved as the author's. A state the agent picks is written to the project.
9. While live playing is heard, an agent's look at the evaluated scene is answered from a second evaluation of the project
   as it stands, with no live input (`Engine::seenByAgent`): `parameter.get`, `list` and `environment.get` modulated
   values, `signal.list`, `camera.get`, `lighting.list`, `scene.get_summary`, `render.probe` without a time, and the
   viewport camera of `render.capture` when the viewport follows the film. Renders already work from a copy.
   `performance.get_stats` can only count the screen's frames, and says so (`includesLivePlaying`).

10. Perform has no status bar, so it shows the same line beside its Monitor heading, on that row: nothing moves when it
    comes or goes. The same condition holds there (amended 28 December 2026).

## Limits

- The second evaluation has no play history.
- It is never loaded or advanced on the frame thread: a large scene takes seconds to load, and this is the moment the
  person is playing. The frame thread only takes the project document it is built from; a worker writes it out, loads it
  and evaluates it. The read waits on the caller's own thread (`api::Session::call`) and then runs; a caller that is the
  frame thread is told to ask again. So the first read after an edit answers late, by the time a load takes.
- Taking that document costs the frame thread 8 to 14 ms on the largest example scene (glowmere-valley-3, CPU, a busy
  machine), once after an edit that is followed by a read; the load there took 3 to 4 seconds. The document carries the
  scene inline, because comparing it with the scene file cost another 6 ms.
- While it is held it is a second copy of the project in memory. It is let go, away from the frame thread, when the agent
  finishes.
- A simulation or character that live playing has moved is shown as a fresh evaluation has it, not as the screen does.
- A smoothed knob gliding on a parameter while a key holds it is let go with the key.
- One base written during agent work, by anyone, keeps a knob's position on that parameter from being kept.

## Amendment, 27 December 2026: who waits for the copy

A person's own reads never use the second evaluation: what they play is theirs to see, and their panels must not be
told to ask again. An agent's read uses it only while something is held or moved: a key or a pedalled note, a knob
left turned (on a parameter or on a control channel), a state a live signal brought on, or live input making sound.
Messages that have been and gone, and a live input in silence, are not that. What a scene state may write to the
project is decided as before.
