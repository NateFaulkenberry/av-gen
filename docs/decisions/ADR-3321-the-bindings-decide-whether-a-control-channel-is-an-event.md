# ADR-3321: The bindings decide whether a control channel is an event

Status: accepted

## Context

A key mapped as an event did nothing when its channel had also been declared. `midi.add_key_mappings` declared a rest for
every signal it mapped, the declaration was read first and made the channel a held one, and a held channel publishes its
value, not the pulse; reading the control source again then put that value back to rest before it was published. The
project was saved that way, and the mapping's status looked healthy.

## Decision

- A channel's kind comes from the bindings that feed it, whatever was declared first. Fed by event bindings alone (a
  note event, an OSC event) it is an event. A held binding (a knob, a note gate, an OSC value) makes it held. A channel
  no binding feeds keeps the kind it has.
- A saved kind that disagrees with the bindings is corrected when the project opens, and the next save writes it.
- A pulse on a held channel (from an event binding sharing it, a tool or direct OSC) is the channel's value for one
  frame. The held value is untouched and comes back on the next.
- The key mapping tool declares no rest for an event signal. A rest already saved for one is kept and ignored.

## Consequences

Routes from such a channel now see an event signal. A pulse weaker than a held value shows as a dip for its frame.
