# ADR-3211: A confidence an agent is told is the share that was right

Status: accepted (asked for by the project's coordinator, 2026-12-25)

## Context

The detectors give a margin: how far the winner stood over the runner-up. The music tools passed it on as `confidence`,
and agents read 0.9 as near certain. On annotated songs that was false: the engine's bar lines at 0.9 or more were right
about six times in ten, its section starts at any number were right about once in four on jazz, and a section label was
told as 1.0 on ambient music with no chorus.

## Decision

**0.8 or more means right at least four times in five, on songs that had no part in setting the number.** Below 0.8 the
number is still about how often such answers were right.

- `music::toldConfidence` (`src/music/calibration.*`) turns the engine's margin into that share, by claim, along a few
  straight lines. The curves never fall, so the order of answers is kept.
- A claim that did not earn 0.8 never reaches it: the engine's beats, tempo, bar lines, section starts and key.
- Section labels stop at 0.5, and builds, drops, breaks and stem relations at 0.7: no real annotated song tests them.
- **Beat This!** keeps its own probabilities: on held songs its beats were right on 32 of 35 told at 0.8 or more, its
  bars on 15 of 17.
- **Apple's key** has two cases: the engine's own reading agrees, or not. Agreement was right on 318 of 357 tuning songs
  but 108 of 142 held ones (76 %), so it is told as 0.75, and the other case as 0.6. No key is ever "high".
- Apple's section starts, which come with no margin, get the one measured share, 0.65.
- What a person marked or edited is stated, not estimated, and is untouched.

**It is applied where an answer is told, not where it is used.** The overview, the event and stem tools and
`audio.get_analysis`' `downbeatConfidence` tell it. The signals, playback, the analysis cache and the stored project keep
the detectors' numbers, so no scene and no project changes.

**The numbers are data.** `tools/music_lab/score/confidence.py` counts answers and right answers at each confidence and
writes `tests/data/music/confidence.json` (counts only, no song named). The test fails if anything told at 0.8 or more is
right less often than that on the held songs, or if nothing is told at 0.8 at all.

**The bar length says it plainly.** The overview's `warnings` begins with it whenever 4 beats a bar is assumed, the bar
windows of `audio.get_timeline` carry a note, and `audio.get_analysis` has `beatsPerBarDetected`.

## Fit and held songs

The curves were set on the lab's tuning sets, GiantSteps and the generated songs. Jazz, the electronic multitracks and
300 Beatport tracks test them, with three
songs added after the curves were set. For the claims that never reach 0.8, the test has nothing to catch, so their curves use
the mean of both groups' shares: the more honest number, since the groups differ widely.

## Alternatives considered

- Improving the detectors' own margins. No threshold on the engine's bar lines, sections or key reaches 0.8 on held songs.
- Changing the numbers at the source. Rejected: `audio.tempoConfidence` is a signal scenes read, and stored projects
  would answer differently.
- Words (high, medium, low) in place of numbers. Rejected: the number already says it, once it is true.

## Revisit when

A detector changes, a source is added, or the held songs gain a kind of music they lack.
