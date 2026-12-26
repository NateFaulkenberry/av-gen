# ADR-3337: A take is played on a fixed clock through the live code

Status: accepted (the player is built as app::TakePlayer; nothing in the app or the tools calls it yet)

## Decision

One take player feeds a take back through the code that handled it live, on a fixed-step clock. Studio playback, offline render and rehearsal all use it.

- The audio sample count is the master clock. MIDI host times are mapped to samples by interpolating between the take's once-a-second `clock` lines, which also removes drift between the two clocks. With no audio, the host clock is the take's clock.
- A MIDI event takes effect on the first video frame at or after its time. An analysis hop takes effect on the first frame at or after its window ends, so nothing is used before it happened.
- The live clock can be given its origin (`LiveSonic::beginAt`); a replay stamps messages from a fixed, non-zero origin.
- The replay path into the mapper skips Learn, the monitor, this machine's device filters and mapped app actions, so a recorded button cannot start a show or switch scenes. Transport comes from the take's own lines.
- MIDI goes through the current mappings, so a changed scene responds to the old playing. Using the take's mappings is an option.
- Mouse moves on sliders are not recorded. Scene switches are recorded; the first version replays one scene.
- A software instrument's sound reaches the input later than its MIDI. Each take has an offset in ms that the person sets, with a suggestion from note starts against audio onsets, never applied by itself.

What cannot be identical to the night: live frames have uneven lengths, the live analysis can drop or delay a hop, quality and resolution differ, and anything moved with the mouse is absent.

The replay tests include the rules of ADR-3320: a press and release inside one frame still shows, and a held key is not saved as the knob's value.

## The setup the player restores

Every key of the take header's `setup` is optional: `values` (parameter path to components: knob positions, response
controls, toggled values), `toggles` (ids of toggle mappings that were on), `pedals` (device slot and channel of each
sustain pedal down), `devices` (the device table the messages' slots index), `sources` and `main` (the input's sources
and main channels), `control` (the mappings of the night) and `liveSonic`. The recorder has to write these.

## Not handled

- Loop on and off in the transport lines are ignored.
- A recorded scene switch and device change are ignored.
- A take with no audio does not drive `audio.*`; a project's own track is read at the render time, not at the
  transport position the take's lines give.
- A key held by live Sonic's note model at Stop is dropped with the session.
