# ADR-3337: A take is played on a fixed clock through the live code

Status: accepted (app::TakePlayer; Studio plays takes through it; no tool calls it yet)

## Decision

One take player feeds a take back through the code that handled it live, on a fixed-step clock. Studio playback, offline render and rehearsal all use it.

- The audio sample count is the master clock. MIDI host times are mapped to samples by interpolating between the take's once-a-second `clock` lines, which also removes drift between the two clocks. With no audio, the host clock is the take's clock.
- A MIDI event takes effect on the first video frame at or after its time. An analysis hop takes effect on the first frame at or after its window ends, so nothing is used before it happened.
- The live clock can be given its origin (`LiveSonic::beginAt`); a replay stamps messages from a fixed, non-zero origin.
- The replay path into the mapper skips Learn, the monitor, this machine's device filters and mapped app actions, so a recorded button cannot start a show or switch scenes. Transport comes from the take's own lines.
- MIDI goes through the current mappings, so a changed scene responds to the old playing. Using the take's mappings is an option.
- What a person moved in Perform is recorded and replayed (ADR-3336). Switches of project are replayed (below).
- A software instrument's sound reaches the input later than its MIDI. Each take has an offset in ms that the person sets, with a suggestion from note starts against audio onsets, never applied by itself.

What cannot be identical to the night: live frames have uneven lengths, the live analysis can drop or delay a hop, quality and resolution differ, and anything moved with the mouse is absent.

The replay tests include the rules of ADR-3320: a press and release inside one frame still shows, and a held key is not saved as the knob's value.

## The setup the player restores

Every key of the take header's `setup` is optional: `values` (parameter path to components: knob positions, response
controls, toggled values), `toggles` (ids of toggle mappings that were on), `pedals` (device slot and channel of each
sustain pedal down), `devices` (the device table the messages' slots index), `sources` and `main` (the input's sources
and main channels), `control` (the mappings of the night) and `liveSonic`. `app::TakeRecorder` writes these, `controls` (control channels a knob had
moved off its rest), `scene` and `startAt`. `values` holds only what a performance moves (mapping targets, the response
controls, the input gain), so a take played on a changed scene keeps the changes. A key held when Record is pressed is
not carried into the take; neither is where a soft-takeover or relative knob stood.

## Not handled

- Loop on and off in the transport lines are ignored.
- A recorded device change is ignored.
- A key held by live Sonic's note model at Stop is dropped with the session.

## Switches of project

A set-list cue, or any other open, while a take records is kept: the recorder writes `scene-<n>.json` (the project file, and where its performed values, held pedals, toggles and mappings stood) beside the events, and a `scene` line naming it at the time of the old project's last frame.
The player makes the switch on that frame, as the project is on disk when the take is played. The project the take was started in is played as it is loaded, unsaved edits included, and is what is open again when playback stops.
A project that is no longer there stops the take from opening, by name. The load itself is not in the replay: the night's picture held still while it loaded, and the replay goes straight on.

## The song

The frame's time is what the live app made it: the transport's second while the transport plays, running on from there when it does not, and a jump resynchronises the engine. So a project's own track is read where it was that night.

## Watching a take in Studio

Play, in Show setup's list, plays a take on the open project, from where the performance starts, with what was heard that night: the take's recording, or, for a take with no recorded input, the project's song, started, stopped and moved with the take's transport. When it ends the project's own transport is where it was, playing if it was. It is watch-only: a small bar says what is playing and Stop, Escape or Space end it; nothing else can be edited or opened meanwhile.
The player keeps to the sound's position (the clock, for a take without sound). Live input, if it was on, is turned off for the take and comes back at Stop, live mode with it. Autosave and set-list cues wait.
Tools may read while a take plays and may change nothing: a call that is not read-only is refused as busy, for every client, because what it changed would be thrown away at Stop.

Work started before playback keeps its result until the take is over: a song analysis or a generated world that finishes meanwhile is installed after Stop (`Engine::takeReplaying`). An analysis is still installed when the take only took the song away for a while, by going to another project or by setting it aside for its recorded input (ADR-3375), and the same audio is back (`Engine::sameAudioAs`), and still refused when the audio itself changed.
The take is played in the engine that holds the project, which loads it again; the interface keeps its Undo history across that load, because the document is the same. It is refused during a show, while recording and while a request holds the project.
