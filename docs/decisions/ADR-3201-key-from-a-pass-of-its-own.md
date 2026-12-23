# ADR-3201: A song's key is read from a pass of its own over the decoded audio

Status: accepted

## Context

A key is the one answer in package G that the stored analysis cannot give. The analysis keeps a 2048-point spectrum per
hop, whose bins are 23 Hz apart at 48 kHz; a semitone at A2 is 6.5 Hz wide, so under about 400 Hz it cannot tell C3 from
C#3 (cosine over 0.8 between their profiles, under 0.4 from a 16384-point window), and a song's bass says most about its
key. A first method (peak picking, Krumhansl, Temperley and a diatonic template, and a "no clear key" gate on
correlation and flatness) said "no clear key" for 442 of 572 electronic songs and scored about 0.15 on them.

## Decision

- `src/music/harmony.{hpp,cpp}`. `computeChroma` runs in the background only, over decoded audio, never in playback.
  Windows of 16384 samples (8192 under 32 kHz), half overlapped; the magnitude on a log axis of five bins to a
  semitone from C2 up five octaves; `log1p(1000 x)`; a running median across 21 bins taken off (a drum hit or noise is
  wide and lifts its neighbours, a note is a narrow peak above them); the best of five tuning offsets inside a semitone
  for the whole song; C2 to C6 folded into twelve pitch classes; each window's profile counts the same whatever its
  level, windows under 5 % of the loudest are left out. The result is one 12-number frame per half second plus how far
  the strongest note stands above its surroundings, a few kilobytes cached under `music-chroma` (ADR-3071).
- The key correlates the mean profile with a diatonic template (tonic 2, dominant 1.5, the other scale notes 1). It
  always names the best key when there is pitched sound, and lists the relative and parallel keys as alternatives.
  "No clear key" is for no pitched sound at all (drums alone, noise, silence): fewer than a tenth of the frames hold a
  note standing 2.0 log units over its surroundings (white noise reads 0.9, a drum kit 0.4, played notes 4 or more).
- Confidence is half how well the key fits (`(r - 0.7) / 0.4`) and half its margin over the best key that is neither
  its relative nor its parallel (`/ 0.15`). The constants were fitted on the tune songs (aam, generated, two real) so
  that "high" (two thirds and over) is right 87 % of the time there.
- With roles known, harmony is heard from the stems that are not drums; otherwise from the mix.
- Every section gets its own key (shorter than 4 s: named as unavailable), so a change of key is visible.

## What it scores

Weighted score (mir_eval), mean over songs, whole-song key: tune songs `aam` 0.66, generated 7 of 8 songs exact (the
ambient song changes key five times and its longest span is read wrongly); score-only sets, never tuned on: GiantSteps
`gs-*` 0.70, jazz 0.63. "High" confidence is right 75 % of the time on gs, 80 % on aam, 38 % on jazz.

**The target (0.60) is not met on music that had no part in the work.** The prototype this was ported from was chosen
with `gs-*` in view, so a second set was drawn afterwards: 300 tracks of the Beatport EDM Key Dataset, none of them in
`gs-*`. It scores 0.54 there, with the exact key right 44 % of the time. Apple's MusicUnderstanding scores 0.68 and 61 %
on the same tracks. A key from this method is a guess to check by ear, and it is the fallback, not the first choice,
where Apple's answer is available.

## Alternatives considered

- Krumhansl-Kessler and Temperley profiles, peak-picked chroma, and a flatness gate: tried first, 0.30 on aam and a
  "no clear key" for 77 % of gs. Rejected: with drums in the mix the profile is flat, and a gate on flatness
  mistakes that for no key.
- An EDM-specific profile: not tried; the prototype configuration was fixed before any score-only set was scored.
- Reading the stored spectra: rejected for the reason above.

## Consequences

The pass costs a fraction of the analysis (one FFT of 16384 per 0.17 s of audio) and must be scheduled with the other
background jobs. A key is advice with a stated confidence: on
unseen electronic music the exact key is right less than half the time.

## Revisit when

A model-free method beats this on a set it was not fitted on, or the stored spectra become finer.
