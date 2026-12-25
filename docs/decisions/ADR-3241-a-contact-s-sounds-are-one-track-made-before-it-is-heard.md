# ADR-3241: A contact's sounds are one track, made before it is heard

Status: accepted. Extends ADR-3233, ADR-3238 and ADR-3240.

## Context

A rule can answer a contact with something to see (ADR-3238). It should be able to answer with something to hear, on
four conditions: a play, a scrub and a render sound the same; the song is never covered; scenes without such a rule do
not change by a sample; and every sound is made here, with no recordings.

Voices started as contacts happen would not meet the first condition. A scrub would drop sounds that began before it,
and a render has no audio device to start them on.

## Decision

- `sound` is a response like the others: `play` (`step`, `thud`, `rustle`, `splash`, `chime`), `hardness`, `pitch` and
  `level`. `contact/sounds.cpp` makes each from sines and noise, as a pure function of its settings and a seed taken
  from the contact.
- All of a piece's sounds are laid out at once in one mono track as long as the piece, off the main thread, from a
  contact scan (ADR-3233). The renderer adds it to the video's audio, and Studio's player reads it at the song's own
  position. Neither starts a voice.
- **Level.** The loudest 50 ms of a sound is 12 dB under the song's level (RMS) over the second around its start, and
  never up: `level`, a lighter contact and the project's own level only take away. A moment quieter than 15 dB under
  the whole song counts as that. With no song, or a silent one, it is -30 dBFS. The level is settled as the sound starts
  and does not follow the music, so nothing pumps.
- **How many.** Six at once for characters and two for crowds, changed with `contact.set_tier`. One that is playing
  plays out and the next finds no place, unlike what is seen, where the newest wins: a crowd would otherwise cut each step off
  after a few milliseconds. The k-th at once has a k-th of the power, so six
  together are about 4 dB over one. Characters and crowds are counted apart, so a crowd does not make a lead quieter.
- One body makes one rule's sound again only when half of the last one has passed. Pushing through grass touches a
  hundred blades, and without this the rustle took every place and half the steps were not heard. What is already
  touching when the piece begins makes no sound.
- Where song and track together would clip, the track gives way. The song's samples are never changed.
- **The analysis never hears it.** The track is added after the samples the analysis gets, and never to the mix that is
  the project's audio.
- `contacts.sound` in the scene holds `on` and `level` for all of them (`contact.set_sound`, and the Audio tab). They
  are applied as the track is played, so changing them does not make it again.
- Studio makes the track again when a second has passed without an edit. Until then the sounds are silent, and the Audio
  tab says so.
- A project where no rule plays a sound is never scanned for this, and its video is given the song's own file as before.

## Consequences

- A render of a project with contact sounds reads the piece once more on the CPU, beside the renderer's warm-up.
- How far a contact is from the camera makes no difference. The scan does not work out the film camera at each contact,
  and doing so would mean evaluating the piece at each one.
- In a live show, characters that find their own way can differ from the scan (ADR-3233), and so from the track. Live
  voices are a later step.
- An image sequence has no audio, so it has no contact sounds.
