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
- The clock's tempo is a line fitted to the times of the last eight beats of ticks, not a gate on single intervals: a
  5 ms jitter at 200 BPM put 13% of intervals outside the gate and the tempo read 117 to 631. The shown tempo moves only
  when the fit moves by more than its own doubt.
- A take records the typed tempo, its changes, where the beat stood and each mark of beat 1, and replays them.
- The player can tap the tempo (the first tap of a run is beat 1) and say "beat 1 now" (the nearest bar line moves to
  that instant). On a followed clock Tap does nothing and a mark moves by whole beats. Live, the transport bar's Mark beat
  button is "Beat 1 now"; the file's marked beat is not used.
- A song position pointer followed by Continue puts the beat there.
- One device's clock and transport are followed: the machine's chosen one, else the first to send, held until it has been
  quiet for half a second. A device switched off is not followed.
- Start, Stop, Continue and song position move playback only for a project that asks (`control.midi.transport`, off by
  default), never while live, from a take, or while an agent's work is kept apart. Stop pauses, so Continue resumes; a
  song position is read at the clock's tempo.

The sustain pedal (CC 64), by device and channel, now holds momentary key mappings, as it already held `notes.*`.
Toggles, triggers and app actions ignore it.

The beat belongs to the show, not to a scene: opening another project while live keeps its place.

Levels, bands and hits still follow the sound. A loaded file and the offline analysis are as before.
