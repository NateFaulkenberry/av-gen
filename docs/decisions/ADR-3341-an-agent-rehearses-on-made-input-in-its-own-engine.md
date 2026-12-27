# ADR-3341: An agent rehearses on made input in its own engine

Status: accepted (not yet built)

## Decision

`rehearsal.run {notes, controls, sounds, seconds, captureAt[], read[]}` is a render job on a take made up from the request and never saved.
It returns frames, and signal and parameter values at the times asked for.

- `sounds` are generated (tone, pad, noise, a drum pattern) or audio files already in the project. Never a take's audio, and never a device.
- It runs in an isolated engine and does not touch the open session, its undo history, the person's takes or any device.
- Results say that the input was made up. They show that things respond, not how real playing feels.
- Refused during a show.
