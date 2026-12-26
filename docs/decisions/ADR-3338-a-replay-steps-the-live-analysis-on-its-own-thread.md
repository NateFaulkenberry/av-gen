# ADR-3338: A replay steps the live analysis on the caller's thread

Status: accepted (built at component level; the engine does not use it yet)

## Context

Live analysis runs on its own threads and the render thread takes the newest frame, so which analysis a video frame sees depends on timing.
A replay must give the same result however busy the machine is.

## Decision

The replay runs the same code without the threads:

- `TakeCapture` is a capture backend for `audio::AudioInput` that opens no device and delivers recorded blocks on the caller's thread, so downmix, gain, trims and sources are the live code.
- `AnalysisRunner::pump` and `ChannelAnalysis::pump` do the work of their threads on the caller's thread. Each refuses while its thread runs.
- The blocks are fed up to the video frame's sample, analysed after each block, then the frame is acquired once, as the render thread does live.

Live mode is unchanged: the threads are started as before and run the same function they ran (`AnalysisRunner::step` is the body of the old loop, moved), `ChannelAnalysis`'s thread is untouched, and `LiveSonic::begin` calls `beginAt` with the host time it used before.
Tests compare the stepped and threaded paths frame for frame and signal for signal, and a replay on a quiet machine with one under load.

## Where the engine must read the take's clock (step 3)

Line numbers are those of main 7e6ce47e2.

`Engine::publishInputSources` (engine.cpp, about 4551):

| Line | Now | In a replay |
|---|---|---|
| `now = steady_clock::now()` | wall time | the take's time for this frame |
| `inputLastFrame_[i] = now` | when the source last had a hop | the same, in take time (the member becomes nanoseconds, filled from one `sourceClockNs()`) |
| `now - inputLastFrame_[i] <= kStale` | 250 ms of wall time | 250 ms of take time |
| the latency ring (`lastBlock`, `nowNs`) | how late an onset was | skipped: it measures the machine, and publishes nothing |

The frame time of live Sonic is not set in `Engine::tick` but in `Engine::update` (about 5915: `liveFrameNs_ = sonic::hostNowNs()`), and once in `setLiveSonic` (about 6576). A replay sets both from the take's frame.
`Engine::tick` matters for another reason: in live mode it takes the frame's render time and step from the wall clock and the audio device. The player builds its own fixed-step `FrameTime` and calls `update`, never `tick`'s live branch.

Branches that ask for `EngineMode::Live` and must also run for a replay in an offline engine:

- `update`: `runner_->acquire()` and `publishFrame` for `audio.*` (about 5940); offline it consumes the file's analysis instead.
- `updateAudioHistory`: the live history rows, when the take has no backing track.
- `setLiveSonic`: refuses an offline engine. The player gets its own entry point, reachable from nowhere else.

In a frame the order is: feed the take's audio up to the frame's sample, pumping the source analysis and then the runner; set the live frame time; `update`, in which the take's messages are applied where `ControlHub::update` drains the inbox and `updateTimeSignals` steps live Sonic.

Also:

- While a take plays, the live MIDI and OSC inboxes are drained and discarded, and `performActions` does not run.
- The input gain, sources, feeds and response controls of the take's header are set before the first block, because the gain applies to blocks as they arrive.
- `watchInputDevice` needs no change: a `take:` capture reports itself connected and unchanged.
- `ControlHub::clockSeconds` (wall time) feeds only the activity lights, the monitor and mapping status. The MIDI clock tracker already runs on the frame's render time, so the player's render time must not jump except on a seek.

## Replay tests for step 3

1. Two replays of a take give the same bus and parameter values on every frame, the second with one frame made to take 400 ms. This is the case that fails while the stale rule reads the wall clock.
2. A source stays active across a slow frame, and goes inactive after 250 ms of take time without a hop.
3. A key pressed and released inside one frame raises its mapped target on exactly one frame, and `notes.noteOn` fires once (ADR-3320).
4. With a key held during playback, a save writes the author's value, not the key's; Stop puts the value back (ADR-3320).
5. A sustain pedal down at the start of the take, from the header, holds notes released during it. A toggle's state at the start is the header's.
6. A seek to frame N equals playing to N, with a held key, the pedal, a toggle and an integrated route (ADR-3339).
7. A recorded program change or app-action button does nothing. A real MIDI or OSC message sent during playback changes nothing.
8. At 30 and 60 fps each event lands on the first frame at or after its time.
9. Playing a take opens no capture device and no MIDI input.
