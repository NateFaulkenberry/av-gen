# ADR-3440: An agent sees which MIDI control was just moved

Status: accepted. Amends ADR-3320 and ADR-3342.

## Context

The owner asked to say "map the knob I'm touching to a macro you make". The assistant could write the macro and the mapping
(ADR-3320) but could not see what was moved: the person had to read "CC 74" off the MIDI panel and type it.

## Decision

One read, `midi.recent_controls`, over the live monitor's ring (ADR-1700): one entry per device, channel, kind and number, newest
first, in the words `midi.add_mapping` takes, with the values reached, whether it looks like an endless knob, and what already
uses it. Keys and key pressure are a separate list, so a held key never passes for "the knob". System messages, program changes,
bank select and channel-mode messages are left out. It is a read: the orchestrator and the engine agent have it, the reviewer
does not (ADR-3371).

Each monitor row now keeps the lowest and highest value folded into it, which data bytes were sent, and whether one was sent twice
running; coalescing kept only the last one.

An endless knob is guessed: every value is a small step either side of 0, 64 or 128, and one was sent twice running. Which of the
three relative codings is named only when what was heard fits one of them.

The call reads what has arrived and does not wait for the next movement. A tool runs on the thread that draws the window, and no
pattern hands a wait off it while still reading the hub safely.

ADR-3342 stands. What is played while an agent works still changes nothing the agent reads of the project and nothing saved. This
read shows the raw messages themselves, which is what it is for; the project changes only if the agent then makes a mapping.

## Consequences

It remembers what the monitor remembers: its last 512 rows, emptied by the panel's Clear. A controller that sends one knob as two
CCs (14-bit pairs) is listed as two. A take playing is not heard (ADR-3337), and the answer says so.
