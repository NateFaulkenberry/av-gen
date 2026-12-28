# ADR-3370: MIDI sources are compared with the open inputs, not only announced

## Context

A source that appeared after an input was opened got connected only by CoreMIDI's added notification. If that
notification was not acted on, or `MIDIPortConnectSource` failed that once, nothing tried again until the input was
reopened: on stage, a keyboard the program never notices. The hot-plug test has failed with its source never
connected, on a hosted CI runner and once on a developer's Mac. The cause of those failures is not known; the runner's
log holds nothing from the case either way.

## Decision

The CoreMIDI run-loop thread compares the system's sources with every open input about once a second, and on
`kMIDIMsgSetupChanged`. A wildcard input takes what is missing; every input retires what is no longer listed, so its
held notes are released (ADR-1701). Both paths go through `onSourceAdded` and `onSourceRemoved`, which connect a
source once. A refused connection is tried again after 1 s, doubling to a minute, and is logged once.

## Consequences

A pass with nothing to change takes a few microseconds, on neither the frame thread nor the receive thread.

`MIDIGetNumberOfSources` reads a copy held in this process, updated only as the run-loop thread handles the MIDI
server's messages (measured: a source made by another process is not listed until the run loop has run). So the
comparison recovers a notification this program missed or ignored and a connection that failed. It cannot recover a
change whose message never reached the process at all, and CoreMIDI offers no call that rereads the list short of
restarting the MIDI drivers, which would interrupt every program's MIDI.
