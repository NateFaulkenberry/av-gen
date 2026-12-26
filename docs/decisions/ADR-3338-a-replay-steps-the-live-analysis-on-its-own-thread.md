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

## Still to do when the engine uses it

These read the host clock in the live path and must read the take's clock in a replay:

- `Engine::publishInputSources` marks a source stale after 250 ms of wall time. A slow render would turn a live source off.
- `Engine::tick` takes the live Sonic frame time from the host clock.
- Anything else that reads a wall clock on the way to a published signal must be listed here as it is found. Latency figures may keep reading it: nothing published depends on them.

`setLiveSonic` refuses an offline engine; the player needs its own way in that no other caller can use.
