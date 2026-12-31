# ADR-3397: Colours that follow the chord

Status: superseded by ADR-3421

## Decision

A project may have a `harmony` block (`params/harmony_palette.hpp` documents it): wheels of twelve colours, times, and
bindings of the root, third and fifth to parameters or to roles of the palette (ADR-1420).

- The colours are written each frame after the routes, as the palette's are, into finals only. They blend in OKLab from where they
  stand, so a change in the middle of another has no step.
- A chord is taken up once it has stood for 0.04 s, a single note for 0.12 s, what is left after a release for 0.25 s, and no
  sooner than `hold` after the last change. A run of notes changes nothing.
- The controls are parameters (`harmony/wheel`, ...), so knobs, tracks, routes and the look picker reach them.
- `chord.*` and `harmony.*` are signals for routes, one frame behind the notes. Bound targets are not behind.

**Source.** The project's notes file, on song time; the keys while any is held, on their own clock. Once they are let
go the colours stay until the song sounds a note. A project with a harmony hears the keyboard with live input off. It opens no port: only what
Studio already has open is heard.

**A seek** replays the harmony from zero on the frames of the render, with the values its timeline gives its controls.
Routes onto its controls, and routes with smoothing from its signals, are not replayed.

**Agents** (ADR-3342): playing is not in saves, renders, undo or an agent's copy. While keys are held, what they colour
reads "held back: live input". After they are let go a kept colour can still show in a read of a light's final colour: the
copy that hides it costs a build of the project for each read, so it is used only while keys are held.
