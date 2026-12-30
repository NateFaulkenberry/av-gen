# ADR-3256: The music's hits can come from contacts

Date: 2026-12-27. Follows ADR-1580 (feeds), ADR-1062 (the response model), ADR-3238 (a contact rule's signal).

## Why

A contact rule can send a signal, and a route or an effect can follow it by name. A scene built on `response.low` and `response.onset` could
not: every route had to be written again. The contact plan left this open until the music work was in.

## What it is

`"feeds": {"hits": "contact.step"}`. `hits`, `low` and `onset` take the name of a signal that a contact rule of the scene sends. `response.low`,
`response.onset` and their envelopes are then those contacts, and the sound has no hits in that class. `beat`, `levels` and the history feeds
refuse it, with the reason: contacts say when something touches, and have no tempo, loudness or spectrum. `audio.set_feeds` takes the same, and
names the signals the scene sends when the one asked for is not among them.

## How

- Hit and envelope are worked out from the list of contacts and the second, as a MIDI note's already are. They are not stepped with the
  analysis, which knows no contacts. A jump builds them at every second it replays, on the bus that reactions read too.
- The envelope is counted from a thirtieth of a second after the contact, about when a frame hears it, so that a hit begins at its full height.
- The lightest contact is half a hit and the hardest a whole one, as with glows and bursts. A walking step touches at about 0.08 of 1, and as a hit of that size
  nobody would see it. The signal itself keeps the contact's own strength.
- The performer's sensitivity and release shape them with the code that shapes a song's hits.
- An effect that starts on `response.low` or `response.onset` is given the contacts' seconds, at the piece's own settings.
- Without a song or a `sonic` block it works too. The route check does not call such a route silent.
- A name no rule sends is a project warning and the mix goes on feeding. A rule that begins or ceases to send it changes that at once.
- A hit may move the character that made it. That is a loop with a frame in it, and a play and a jump go round it alike.
- The onset's register (`response.onsetLow`, `Mid`, `High`) keeps its last value: a contact has none.

## Found on the way

What contacts and set pieces send was put on the bus after the sources and the scene's states had looked at it, and it is gone when the frame
ends. An envelope or a state change set to such a signal never came. Both are now told first. A frame that is drawn again, as a paused window
does, tells them nothing, or each drawing would count.

A jump did not count them at all: the pass that replays envelopes and states knew the song and nothing else. It is now told the same contacts and
set pieces at the same seconds. Set pieces are remembered for a minute or 128 events, so one older than that is not counted after a jump. With no
analysed track there is no such pass, as before.

## Checked

`tests/integration/test_contact_feeds.cpp`, seven cases, each seen failing with the part it guards switched off: the feed itself, the feed in a
jump's replay, the order, the frame drawn again, what a jump's envelopes and states are told, the half hit, the song's own hits kept out, the feeds that
refuse a contact, and a name that no rule sends.
Played and jumped values are compared at every frame for a quarter of a second after four jumps.

Not tried: a show on a stage, and a live window on its own clock.

## Limits

- A state changes when its signal comes after having been away. Two steps on neighbouring frames are one to it. An envelope and a random source hear both.
- Frames on which only the drivers are worked out, as a particle system's warm-up does, see no contact signals.
