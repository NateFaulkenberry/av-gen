---
name: audio-analysis
description: How to investigate a piece of music with AV Gen's audio tools before making choices that depend on it - what to read and in what order, how far to trust each number, how to check a surprising finding, and the short written reading of the song to end with. Read before describing a song, choosing its key moments, choosing feeds or writing its sections.
---

# Investigating a piece of music

Marker: AVGEN-SKILL audio-analysis

You cannot hear the song. You read what the engine measured on the finished audio. If the project has no audio of its
own, there is nothing to read: say so and ask for the song, and never import one to try the tools or a link on. This
sheet is about finding out what the music does; it does not choose what the scene should do about it.

**Not detected, by any tool here: chords, chord changes, melody, notes, and time signatures such as 5/4 or 7/8.** Do not
state one, and do not infer one from a key, a band or a tempo. If the request turns on it, say so and ask the person.

## Read as much as the question needs, and stop

Start from the request, not from the tools.

- **One part, one response** ("make the lamp pulse with the kick"): `audio.list_stems`, then `signal.list {query}` for
  that stem's signals. If the kick has a stem of its own, you are done. Skip the rest of this sheet.
- **One moment** ("what happens at 1:20?"): the overview, then step 5 on half a minute round it.
- **The whole song** (a scene, a cut or a plan built on it): every step, in order.

1. `audio.get_song_overview`: length, tempo, sections, what each stem does, the key, the loudness, whether the beat looks
   steady, and the silences. Read `warnings` first, then `unavailable` and every `note`: they say what would spoil a
   plan, what is missing and how to get it.
2. If it has no sections, key or loudness and the question needs them, run `audio.analyze_song`, `job.wait {id}` with
   the `job` it returns, then `audio.use_analysis` once for a new song. With `cached` true there is no job. `parts`
   names each source and why another did not answer. Never replace a project's stored analysis unless asked. A song too
   short or too even has no sections: work from step 5.
3. **Sections.** Read down the list for what changes from one to the next: `entering`, `leaving`, energy, onsets per
   second, brightness. `activeStems` lists only stems that play for half the section or more, so a short part is missing
   from it. For a whole-song question, also read what happens apart from the sections: `audio.find_events` lists
   entrances, exits, silences, builds, drops and breaks with the reading each came from, and then one coarse pass,
   `audio.get_timeline {sources, features, step}` with a step of a second or a few, `rms` for the mix and every stem,
   then `onsetRate` and `brightness` for the mix; `audio.get_timeline {values: "mean"}` halves the answer when the
   peaks do not matter. A four-minute song at a second a point is not joined, with many stems too. Where the pass shows a clear step inside a section, the finder missed an edge: cut the song there
   yourself and say so. One very long section among short ones usually hides several. Silences are listed in the
   overview and by `audio.find_events`; sections do not mark them.
4. **Stems.** Who plays when (`activeShare`), who is busy, who is bright. `firstEntry` and `lastExit` hide the rests
   between them: `audio.find_events {stem, types}` gives every entrance and exit of one stem.
   A part with a gap in every bar floods that list and pushes the rest off it: ask for `build`, `drop` and `break` on
   their own, then for each other stem. A stem noted as silent may
   still hold short, sparse hits: check its `rms` in the coarse pass before you leave it out. If it matters which parts
   move together, use `audio.compare_stems {stems, start, end}` on those parts.
5. **Ranges.** `audio.get_timeline {sources, features, start, end, step}` on the few places the answer turns on, with a
   short step: a second or so for a build or a fade, a fraction of a second for a hit or an exact edge. A wide window's
   `mean` hides a short event; look at `max` too (leave it out with `values` only for a coarse pass). `energy` follows
   brightness, density and width, not loudness, and arrives late: use `rms` for loudness and to place a change. If
   `joined` is above 1, shorten the range.

## Three kinds of statement, never mixed

- **Measured**: level, loudness, bands, brightness, width, onsets per second, when a stem is active. State them
  plainly, with units.
- **Estimated**: tempo, beats, key, section edges, labels and groups, events, how two stems relate. Give the confidence, what it
  rests on and any `alternatives` when the answer depends on them.
- **Your interpretation**: "tense", "euphoric", "the emotional peak". No tool reports a mood. Write it as yours and put
  the readings behind it in the same sentence: "I read 1:04 to 1:20 as tense: the bass is gone and onsets double while
  the level holds."

If your interpretation disagrees with a measurement, the measurement stands, or you say why you set it aside.

## Where the numbers are weak

- **Beats** are good on steady 4/4. They are weak where half or double the tempo also fits, where the tempo changes, and
  in odd metre. The speed can also double for part of a song, and the bar counts of those sections are then wrong.
- **A beat is reported even when the music has none.** Low confidence and `steadyBeat` in the overview are the warnings,
  and both are advice, not proof. Do not build on a beat you have not checked.
- **Beats per bar is assumed unless the overview says a model found it**, and then `warnings` says so. In 5/4 or 7/8 it
  is always 4 and every bar line, bar number and phrase is wrong. Before you time anything to an assumed bar, check that
  the drums' pattern repeats every four beats (`audio.get_timeline`, `onsetRate` by beat); if it does not, or you can't
  tell, use seconds. When a model did count the beats, believe it.
- **Section edges** are often off by a second or more. Before anything has to land on one, find the change itself with a
  fine timeline, or as an event from `audio.find_events`. Builds and drops are its least certain events: read the
  basis it gives, and check one that would change your plan.
- **Most builds in finished songs are not listed.** The rules look for a level that climbs, and a loud, finished mix hardly
  gets louder. No build in the list does not mean no build. A part named for it (build, riser, rise, sweep, fill) shows
  where one is: `audio.find_events {stem, types}` with `entrance` and `exit` gives its times. Without such a part, look at
  the bars before each big entrance for onsets, brightness or `bass` that change step by step.
- **Section labels** are guesses from energy: music with no verse or drop still gets those words. Say what the section
  does and leave the label out unless the person uses it.
- **The key is a guess.** Apple's reading is the better one; the engine's own was the exact key less than half the time on
  electronic music in testing. The relative or parallel key is the usual miss: give the source and the confidence, and say
  "check by ear". No chords are reported: an edge
  where level, density and brightness all hold may be a change of harmony or a mistake, and you can't tell which. Two
  parts you find alike may still have different chords, so say "alike in level and density", not "the same".
- **Confidence** is how often such an answer was right on test songs. At 0.8 or more you may build on it. Below that,
  check it a second way first; near 0.5 it is a coin toss. Section labels, builds, drops and stem relations have no real
  songs behind their number, so it stops at 0.7 or below: go by the basis.
- **"together"** means two stems coincide more than chance would give. It never means one drives the other. "same grid"
  is not a relationship at all. "too little to say" is normal for slow parts with few onsets; compare their level over
  time instead. A `lagMs` under about 60 is usually right to 15 ms or so; a longer one is often the distance to the
  next note, so do not time anything to it.
- **Nothing names an instrument.** Use the artist's stem names and roles, and describe the rest by what it does ("the
  bright, sparse part").

## Check anything surprising a second way

A finding is surprising when it would change your plan, contradicts the stems, or sits on a low confidence. Check it
with something that does not share its weakness:

- the moment itself: a timeline round it on the mix, a few seconds each side;
- a stem alone: does the part that should cause it change at that time?
- the same place elsewhere: does the other section in its `group` do it too?
- a beat: set the onset rate of the part that marks the pulse (not the busiest one) against the tempo and its
  `alternatives`. If two of them fit, give both.

If two ways disagree, or there is no second way, write "I can't tell", say what you saw and what would settle it. That
is a useful answer. A confident guess is not.

## Common questions

- **What carries the rhythm?** Among the stems that play through most of the song, the one with many onsets and a
  `peakRmsDb` far above its `meanRmsDb`. Onsets alone mislead: repeated chords can have as many as the drums.
- **What makes this moment different?** Timeline from before to after it, mix and stems. Name the part that enters,
  leaves or changes; if none does, say which band, brightness or width moved.
- **How do two choruses differ?** Check their edges first, then `audio.compare_sections {a, b}` with their ids: what
  changed (with units), what did not, and what could not be measured. A stem that plays in one only is the first thing
  to look for. If nothing differs, say so; that is a finding. For a change inside one section, read both ranges with the
  same step instead.
- **Where does the energy turn?** In the coarse pass first, then finer on each side of the largest steps. A step in one
  stem and a step in the whole mix are different events. A slow climb has a start and an end: give both.
- **What is worth reacting to?** What changes clearly, more than once or at an important moment, and that a listener
  would notice. A part that never changes is a steady texture, not a list of events.
- **No beat** (low tempo confidence, few sharp onsets): stop using beats and bars. Use entries, exits, swells and slow
  changes in level and brightness, in seconds.
- **No stems**: use the mix's bands and `onsetRate`. Say that you see registers and not parts, and that stems would
  settle who plays what.
- **A busy stem hides a quiet one**: the mix's onsets and level follow the loudest part, and a loud wash or riser can
  make steady hits vanish from the mix's `onsetRate`. Ask for the quiet stem alone, and use `level`, which is relative
  to that stem, rather than `rms`. That is for reading; to drive a picture, the audio-visual-direction sheet says which.

The questions are the same for any music; the answers are not. Dance music may turn on the bar where the low end drops
out. A slow ambient piece may turn on one layer fading in over half a minute, with no beat, no drop and no chorus to
find.

## End with a short reading

For a whole-song question, write this, and nothing longer:

1. **What it is**: one or two sentences. Length, tempo if you trust it (else "no steady beat I can confirm"), density,
   the main contrast.
2. **The arc**: each section with its times and what it does, one line each. Merge neighbours that do the same thing,
   and mark the edges you placed yourself.
3. **Who does what**: one line for each stem.
4. **Three to five moments that matter**: the time, what happens (measured), and why it matters (yours).
5. **What is uncertain**: what you could not settle, and what it would affect.

For a smaller question, answer it in a sentence or two with the readings behind it.

## Two tools change the project

Reading never does. These do, so use them only when the request is for a change that rests on them, and say what you
did.

- **`audio.set_feeds`** chooses which source runs the beat clock (of a loaded song; live
  the beat is the MIDI clock or the transport's tempo), the hits, the levels and the audio history for the
  whole project. Right when one stem clearly carries what a feed should follow and the mix muddies it. Read
  `audio.get_feeds` first: feeds already set are someone's choice, and everything that already reacts will change with
  them. Wrong for one response: route that stem's own signal and leave the feeds alone. `hits`, `low` and `onset` can also follow
  what touches in the scene, by the signal a contact rule sends: `audio.set_feeds {hits: "contact.step"}`. The beat and the levels cannot. Wrong for the beat when no stem
  has a steady pulse.
- **`audio.apply_sections`** writes the found sections into the project, where section signals and the timeline use
  them. Right when the work will be cued to sections and you have checked the edges that matter. Wrong when
  `sectionsFrom` shows the project has its own, when you are only answering a question, and when the edges did not
  survive a check.
