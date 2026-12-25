# ADR-3208: A read after a seek is at the playhead, and the tools reach a route's depth signal and a track's loop

Status: accepted, 2026-12-25

## Context

An agent planned a film with the shipped skills and tools, and met four gaps.

- On a host that runs no frames (`avgen serve`), `sequencer.set_playhead` moved the transport but not the instant the host
  holds. `signal.list` after a seek returned the values from before it, and `transport.step` after a seek to 130 s
  went to 0.03 s.
- `depthSource` (ADR-900) and a track's `loopLength` are in the project file and in the panels, and no tool could set them.
- The direction skill did not say that gain comes before the threshold, that a stem's bands do not read 0 in silence, or
  that `transport.step` plays a whole song in seconds.

## Decision

- **A seek moves the held instant.** `Engine::seekSeconds` sets it on an offline engine, whose transport follows it, and
  marks the published frame out of date on every engine, so the next read evaluates the frame at the playhead once.
- **`modulation.create` and `modulation.set_route` take `depthSource`, `depthMin` and `depthMax`.** A signal that does not
  exist is refused, and so is a range with no signal. An empty `depthSource` puts the route back to full depth.
- **`sequencer.add_keyframe` takes `loopLength`**, in the track's time base. Left out, the track's loop stays as it is.
- **The skill says the three things**, in general terms.

## Consequences

- `transport.step` after a seek goes on from the playhead. A caller that relied on it starting over must seek to 0.
- A stem's bands still read something in silence. A gate on them would change what existing projects do, so it is not
  part of this.
