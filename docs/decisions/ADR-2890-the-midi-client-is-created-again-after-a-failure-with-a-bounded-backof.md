# ADR-2890: The MIDI client is created again after a failure, with a bounded backoff

Status: accepted

## Context

Creating the process-wide CoreMIDI client failed once (the MIDI service was not up at launch) and was never tried again until restart: every later open of a MIDI input or virtual source reported "CoreMIDI client unavailable".

## Decision

`MidiClientRetry` (src/control/midi_backend.hpp, pure, caller-supplied clock) says when another attempt is due: 2 s after the first failure, doubling to 60 s, and at most 12 attempts in all. `ClientHost::client()` asks it, so the next open (and the device-list refresh, which nudges a client that already failed, `listMidiInputs`) tries again once the wait is over. A client that was never asked for is not created by a list. Nothing is logged per attempt; the one line is "MIDI service is available now" when a retry succeeds. The owner's MIDI rig preferences are not touched. `test_midi.cpp` steps the policy with a fake clock.
