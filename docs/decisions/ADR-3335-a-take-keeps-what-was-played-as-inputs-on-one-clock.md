# ADR-3335: A take keeps what was played as inputs on one clock

Status: accepted (format, writer, reader, recovery and app::TakeRecorder built; no control records yet)

## Context

A person wants to record what they play, play it back, try it on a changed scene and render it at full quality.
A recording of the picture can do only the first.

## Decision

A take holds the inputs. It is a folder `<project>/takes/<name>/`:

- `take.json`: format, version, state (`recording`, `complete`, `recovered`, `failed`), the MIDI host time of the take's start and end, the audio layout, counts of what was lost or clipped, and `setup`.
- `events.log`: one JSON object per line, only ever appended: `midi` (the message as drained, before NRPN decoding, with its device slot), `osc` (address and numbers), `transport`, `scene` (a switch of project, ADR-3337), `device`, `clock` (a sample position and the host time it arrived) and `gap`.
- `audio.wav`: 24-bit PCM, every input channel, before input gain. RF64 past 4 GB.

`setup` is the state playback starts from, so that a replay does not depend on what the session holds later: devices and their slots, main channels, input sources, feeds, input gain, the response controls, the scene, the project's mappings, and every knob position, toggle state and sustain pedal that is down at the start.
The recorder fills it (ADR-3336).

One writer thread drains a lock-free audio ring and a lock-free event queue. The capture callback and the engine thread never allocate, lock or touch a file.
Input the disk could not keep up with becomes silence of the same length, is logged as a gap and is counted, so the audio stays on the sample clock.
Both files are put on disk and the WAV header rewritten about once a second.

OSC keeps numeric arguments only (at most eight). An address longer than 127 characters is not recorded at all, because a cut one could name something else; the header counts them (`refusedAddresses`). The same holds for a device id.

The calls made on the capture and engine threads are checked not to allocate, with the test binary's `operator new` probe.

A take is never overwritten. After a crash, recovery drops a half-written last line, takes the audio's length from the file, and marks the take `recovered`; at most about a second is lost.
The writer holds a file lock on the event log, so recovery refuses a take another copy of the app is still recording.
A failed write stops the recording and states why; the show carries on.

Sizes: about 17 MB a minute for stereo at 48 kHz, 69 MB for eight channels, and for MIDI usually well under 1 MB.

Takes are found by scanning the folder, so recording does not make the project unsaved. Save As copies them.
Export bundle leaves them out, because audio may hold a voice (the owner can change this).

## Consequences

24-bit audio cannot hold input beyond full scale; such samples are clipped and counted. Live float input differs from the stored input below -144 dB, so a replay matches the night's signals closely and not bit for bit. Two replays of one take match exactly.
