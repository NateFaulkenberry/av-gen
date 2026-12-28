# ADR-3359: While live, the tempo is a MIDI clock or the transport

## Context

Live input had its beat from a causal tracker listening to the sound, unless the project asked for MIDI clock. A typed
tempo and a marked beat applied only to a loaded file. The owner decided that nothing should guess a tempo during a
performance.

## Decision

Live means a live audio input, or a live project with no song loaded. While live:

- The beat is a MIDI clock that is arriving and has a tempo, running or not, and otherwise the transport's tempo, 120
  until one is set. `control.tempoSource` is not consulted; it still decides for a loaded file.
- One position drives every reader: `beat.*`, `audio.beat`, `audio.beatPhase`, `audio.beatCount`, `audio.tempo`, the
  `music.*` metre events, the shaders' beat phase and the agent tools. It moves at the current tempo and is drawn onto
  the clock's ticks at a quarter of that rate at most, so a clock arriving, leaving or jittering never makes it jump,
  go backwards or beat twice. Start and Continue put it at the sender's position.
- The shown tempo is smoothed and moves only past a quarter BPM.
- A take records the typed tempo, its changes and where the beat stood, and replays them.

Levels, bands and hits still follow the sound. A loaded file and the offline analysis are as before.
