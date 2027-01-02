# ADR-3389: Opening a project never starts the transport

- Status: Accepted (2027-01-01), the owner's request
- Amends: ADR-1025 (live input), ADR-1342 (a live scene plays until the projection stops) and ADR-3444 (a show
  opens what it needs).
- Code: `src/app/live_mode.{hpp,cpp}` (`serviceLiveInput`, `playOnLaunch`, `playOnStartProjection`,
  `switchKeepsPlaying`, `resumeAfterSwitch`, `LiveShow`), `src/app/application.cpp`.
- Tests: `tests/unit/test_live_without_switch.cpp`, tag `[adr3389]`.

## Context

Some projects opened with the playhead already moving. Loading parks the transport at the start, but the editor's
live-input service played it again on the frame live input turned on, when there was no audio file. Opening a live
project after one that was not live did that; after another live one it did not.

## Decision

A project always opens stopped at the start. Playback starts only where a person or a flag asks for it:

- the transport's own controls, and a mapped MIDI or OSC transport command;
- **Go live**, and **Start projection** (of a live project, or of one with no song);
- a set-list switch made while the transport plays or the projection runs;
- `--play`, which now works without an audio file, and the live speed test (`--live-profile --mode live`).

`--live` turns live input on and no longer starts the transport; add `--play`. Another project opened during a show
does not start the transport either, unless a set-list switch asked to keep playing.

## Consequences

- A live scene's camera and timeline wait for Play. Its audio and MIDI reactions do not: they run while stopped.
- A script that opens a live project and expects the camera to move must pass `--play`.
- A switch from a project outside the set list, made while the picture moves, keeps playing through the same rule as
  any other switch. If it stops to ask about unsaved changes, the next scene opens stopped.
- With an input open, `Engine::positionSeconds()` counts what was captured and moves while the project is stopped.
  Whatever a person reads as the playhead (Create, Director, a clip added at the playhead, the draft picture, what the
  assistant is told) asks `Engine::playheadSeconds()`, the transport's own place. Signals, meters and live input keep
  the captured time.
