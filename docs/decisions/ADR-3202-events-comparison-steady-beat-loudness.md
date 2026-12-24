# ADR-3202: Events and section comparison are rules, the steady-beat judgement advises, loudness is libebur128

Status: accepted

## Context

Package G answers what happens in a song (entrances, exits, silences, builds, breaks, drops), what changed between two
sections, whether the music has a steady beat, and how loud it is. The beat tracker always draws a grid (267 beats on
an ambient song, confidence 0.17), so its confidence cannot say whether there was a beat.

## Decision

- **Events** (`src/music/events.{hpp,cpp}`) are rules over the mix's own readings in half-second windows, better with
  stems; every event says in plain words what was seen (`basis`). Entrances and exits come from each stem's activity
  spans. A silence is under -60 dBFS for a second; entrances and exits at its edges are folded into it. A build is at
  least three bars of rising evidence from at least two readings (level, brightness, onset rate, the low end thinning,
  a riser-like stem), one of them the level or a swelling part, as a ramp (no one second holding 60 % of the rise) that
  climbs 3 dB; it ends where the rise ends. A rise longer than 16 bars is searched for the stretch that climbs furthest,
  also through a swelling stem when the mix's level does not move. A break is the low band 9 dB under its usual for two
  bars with the level falling, coming back after. A drop needs a build or a break before it and an arrival where it ends
  (low band up 6 dB and level up 2 dB, held for two bars); after a break alone it must also come back louder than it was,
  or it is just the break ending. A riser followed by nothing is a build with no drop; a fade-out is not a break. Bars
  come from the beat grid when it is usable, else two seconds.
- **Section comparison** (`sections_compare`) names stems entering or leaving, level, brightness, onset rate, width,
  band balance and length, with from, to and units, only where the change exceeds the ordinary variation inside the two
  sections (the larger standard deviation of two-second windows, or a floor).
- **Steady beat** (`analysis::judgeSteadyBeat`) is a judgement with a confidence and a plain-words basis, over 12 s
  windows: onsets repeat at one period (against the same onsets shuffled in time), or sit on a regular lattice, or the
  tracker's own beats are even and land on the hits. It is advice only: `detectStructure` uses the tracker's beats when
  there are eight or more, exactly as before, so no result changes for a song with a tracked grid (checked: beats,
  downbeats, tempo, meter and sections byte-identical on 123 songs of the aam, cand, jazz and msx sets). Sections are
  found on a fixed 0.5 s time grid, marked "found without a beat", when there are fewer beats or `forceTimeGrid` is set
  (off by default). A first version let the judgement remove the beats; it called 12 of 50 jazz songs beatless (jazz
  beat F 0.87 fell to 0.66), so it was made advisory.
- **Loudness** (`src/music/loudness.{hpp,cpp}`) is integrated, short-term maximum, range and true peak from libebur128
  1.2.6 (MIT, pinned commit by CPM; licence in THIRD-PARTY), background only; a 1 kHz stereo sine at -23 dBFS reads
  -23.0 LUFS within 0.1.

## Alternatives considered

- A learned model for events and keys: rejected, no weights or datasets may be committed and rules can say what they saw.
- Letting the steady-beat judgement remove beats from the result: rejected (above).
- Thresholds tuned on every set: rejected; only tune and generated songs were used, and the sensitivity of each event
  threshold is reported with the package.

## Consequences

Events are only as good as their thresholds, which were checked on eight generated songs and read on five real ones:
builds and drops are the least certain, and are reported with confidence from the number of readings that agreed.

## Revisit when

Events are needed on songs whose builds are not ramps, or a judgement of the beat that does not miss swung jazz is found.
