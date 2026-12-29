# Music intelligence, part 5: how good it is

2026-12-25, with the stem and build checks of 2026-12-29. What the finished song analysis gets right, by kind of music, where it fails and why. The targets it is held to are in [04-targets.md](04-targets.md).

## In short

- **Beats, bars, tempo and sections are clearly better than the engine's own** with the default order (Beat This! for beats, Apple for section starts and key, the engine for the rest).
- **Steady 4/4 music is the safe case.** Beats score 0.90 to 0.95 on dance music, jazz and computer-composed songs.
- **Five things still go wrong:** half or double speed on some songs, bars in any metre but 4/4, section starts on slow music with no beat, a key that is wrong on about one song in four, and builds, which are mostly missed in finished songs.
- **"High confidence" now means it.** Anything told at 0.8 or more was right at least 80 % of the time on songs not used to set it.
- **Chords, melody, 5/4 and 7/8 are not detected** (ADR-3212).

## How it was tested

- Every method hears only the mix. Entrances, exits and events also use the stems.
- Beats and bar lines: F-score within 70 ms. Sections: F-score of the inner boundaries within 3 s. Key: the standard weighted score (1 exact, 0.5 a fifth away, 0.3 relative, 0.2 parallel).
- "App" is the order a project gets. "Engine" is AV Gen with neither Beat This! nor Apple's analysis, as on a Mac before macOS 27 with no model.
- The scorer and converters are in `tools/music_lab/`. No song is in the repository.

**Scored again on 2026-12-29.** The engine's own analysis was run again, on that day's code, on 106 songs (the jazz, Tiny AAM and mshoxxDB songs, the generated songs and ten real ones with stems). Every beat, bar, section, key and tempo was the same as before, so every figure below stands. Beat This! and Apple were not run again, because the code around them has not changed since; their earlier answers were scored with the new engine answers. The songs scored for key only, and Candombe, were not run again.

## By kind of music

| Music | Songs | Beats, app / engine | Bars | Sections, 3 s | Key |
|---|---|---|---|---|---|
| Jazz (JazzSAMBA) | 50 | 0.90 / 0.80 | 0.88 / 0.50 | 0.70 / 0.42 | 0.86 / 0.63 |
| Computer-composed, mixed styles (Tiny AAM) | 20 | 0.95 / 0.81 | 0.94 / 0.56 | 0.58 / 0.60 | 0.60 / 0.66 |
| Electronic, dance (mshoxxDB) | 5 | 0.90 / 0.77 | 0.87 / 0.75 | not annotated | not annotated |
| Electronic, game and 8-bit | 8 | 0.81 / 0.47 | 0.72 / 0.27 | | |
| Electronic, calm | 5 | 0.72 / 0.74 | 0.60 / 0.27 | | |
| Candombe drumming | 35 | 1.00 / 0.64 * | | | |
| Electronic, key only (GiantSteps+) | 572 | | | | 0.84 / 0.70 |
| Electronic, key only (Beatport) | 300 | | | | 0.68 / 0.54 |

\* Beat This! was trained on Candombe, so its 1.00 says nothing. It is left out of every decision.

The tempo is right on 45 of 50 jazz songs (engine 31).

**Generated songs.** Events (builds, drops, breaks, entrances, exits): precision 0.96, recall 0.95, and no false drop on the song built to provoke one. These songs run as a test in CI.

**Entrances and exits on real songs, given the stems:** F-score about 0.99 against the loudness rule. The rule is ours, so this shows the code does what it says, not that a listener would agree.

**Songs added at the end**, with stems, after everything was set. Sections, app / engine:

| Song | Music | Tempo | Sections, 3 s | Note |
|---|---|---|---|---|
| "Take On The Seas" | Rock, 30 stems | not published | 0.90 / 0.56 | sections read, not heard |
| "Letting You" | Industrial rock | twice too fast (187 for 91) | 0.73 / 0.42 | sections published by the maker |
| "Eat My Shorts" | Experimental | right (engine wrong) | 0.80 / 0.57 | sections read, not heard |
| "Living Room Floor" | Band | right | 0.77 / 0.61 | sections read, not heard |
| The Spheres excerpt | Orchestral | none published | 0.53 / 0.55 | sections read, not heard |
| "Ghostly Ambience" | Ambient drone | none | 11 boundaries given, 15 by the engine | nothing in it changes: every one is false |
| "Lithium", held back until now | Electronic | right | not annotated | key wrong (C minor for G minor); the engine had it right |

These are single songs. They show how it behaves on such music, not an average for it.

## How the stems line up, on real songs

`audio.compare_stems` was checked on ten songs with 7 to 38 stems. Every pair it returned (up to 50 a song) was worked out again by `tools/music_lab/score/stems_check.py`, which shares no code with AV Gen and finds the notes itself, or reads them from the published note files where there are any.

| Check | Result |
|---|---|
| Pairs told as "together" that do coincide more than chance | 137 of 141 |
| The same verdict, together or not, under the same rule | 338 of 405 |
| Pairs only the check calls together | 29. Most involve busy drums: AV Gen says "same grid", the more careful answer |
| Two microphones of one take ("Take Five": drums, piano) | both together, 97 and 99 % of notes, no lag |
| Against published notes ("Ches") | 10 of 11 pairs the same verdict; the two together pairs right, no lag |
| Lag within 15 ms of the check, when it is under 60 ms | 110 of 137 |
| Lag over 60 ms | 2 of 4. It can be the distance to the next note |
| Bands both parts carry | a clear miss or a clear extra in 35 of 461 pairs |

So "together" can be trusted, and "same grid" sometimes hides a real pairing.

## Builds on real songs

Three songs have stems the artist made for a build ("Sodium", "Potassium", "Lithium"). They play 11 times in all.

**The rules found 1 of the 11**, and none of the five in "Sodium". On the generated songs they find nearly all. The rules look for a level that climbs, and a finished, loud master hardly gets louder: the build is in what the part does, not in the level. The builds and drops it did claim on real songs were not checked by ear, so nothing is said here about false ones.

The audio-analysis skill now tells an agent this: no build in the list does not mean no build, and a part named for one shows where it is.

## The failures, and why

| Failure | Where | Why |
|---|---|---|
| Double speed, told as sure (0.91) | "Letting You" | Its drums play twice as fast as the published beat. A listener might count either |
| Boundaries in music that does not change | "Ghostly Ambience", 11 false ones | Both finders always look for a change. `steadyBeat` says there is no beat, but nothing says there are no sections |
| Entrances 1.9 s late | "Lithium" with its stems | Its stem files start 1.9 s before the master. Every time is late by the same amount. A stem's offset in the project corrects it |
| Half speed | 5 of 50 jazz songs, 3 of 18 electronic ones, "Sodium" (71 for 140) | The model hears a slower pulse that also fits. The tempo's `alternatives` name the double |
| Bars wrong in 5/4 and 7/8 | "Take Five" 0.34, a generated 7/8 song 0.38 | The beats are right (0.90, 0.91). Bars are then counted in fours. The tools say so first |
| Beats lost in three against four | A generated polyrhythm, 0.29 | The model follows the three, at 75 instead of 100 |
| Beats lost when no part marks the pulse | A generated call-and-response song, 0.37 | The parts play between the beats by design, so nothing in the sound says where the beat is |
| Late in a tempo ramp | "Ches", last quarter 0.40 of a song that slows from 137 to 100 | The model gives up following near the end. The tempo told is the main one |
| Sections missed with no beat | A generated ambient song, 0.00 (engine 0.67) | Apple gave one boundary, none within 3 s of the four true ones. The engine's own beatless path finds them, but Apple is asked first |
| A beat claimed where there is none | The same song: 4 beats in 90 s | `steadyBeat` says there is none, and it was right |
| Repeats grouped badly | Tiny AAM, 0.13 worse with Apple's starts | Groups are the engine's, over Apple's boundaries. Not used for anything automatic |
| Key off by a relative or a fifth | About one song in four | The usual mistakes of every key finder. Never told as sure |

Not fixed here: sections for beatless music could go back to the engine's own when `steadyBeat` says there is no beat. One generated song and two real ones are too few to change the order on.

## Confidence

What an agent is told, on songs that had no part in setting it (jazz, mshoxxDB, Beatport and the late additions):

| Claim | Right when told 0.8 or more | Before |
|---|---|---|
| Beats, Beat This! | 32 of 35 | the same |
| Tempo, Beat This! | 33 of 35 | the same |
| Bar lines, Beat This! | 15 of 17 | the same |
| "There is a steady beat" | 38 of 38 | the same |
| Engine's bar lines | never told 0.8 | 12 of 23 |
| Engine's key | never told 0.8 | 4 of 6 |
| Apple's key, where the engine agrees | never told 0.8 (now 0.75) | 108 of 142, told as 0.85 |
| Any section start | never told 0.8 | 980 of 1463 for Apple's |

The counts are `tests/data/music/confidence.json`, and a test holds the promise (ADR-3211).

## The same song twice

The engine and Beat This! gave the same answer in every repeat tried. **Apple's analysis does not, quite.** On 40 songs run twice, all its section starts came within half a second of the first run on 37 (92 %), and the key was the same on all 40. On the other three a start moved, or one appeared. This is why an answer is chosen once and stored in the project, and why no section start is told as sure.

## Against the targets

| Target | Result | |
|---|---|---|
| Beats, bars, tempo, sections clearly better than the engine | Yes, all four | met |
| Repeats clearly better | No: 0.13 worse on Tiny AAM | missed; nothing depends on it |
| Key clearly better on every set | Loses 0.055 on Tiny AAM, gains 0.14 or more on 922 other songs | exception, written in ADR-3204 |
| No steady 4/4 song called beatless; the beatless song recognised | 38 of 38, and yes | met |
| Events, precision and recall 0.8 | 0.96 and 0.95 | met |
| No false drop on the trap song | None | met |
| Entrances and exits 0.8 | 0.99 | met |
| Integrated loudness within 0.1 LU | Yes, in the unit tests | met |
| High confidence right 80 % of the time | Yes, after recalibration | met |
| Two runs agree on 90 % of songs | 92 % | met |
| Notes 0.60 (Basic Pitch) | 0.16 | dropped |

## How long it takes

Measured on 2026-12-29 with `tools/music_lab/score/bench.py` on an M2 Max with 64 GB, through `avgen serve` as an agent runs it. Each run was a new process with an empty cache. The figures are medians of five runs (three for the 38-stem song), after one warm-up run that is not counted.

| | 4:25 song, 12 stems | The same, engine only | 5:17 song, 38 stems |
|---|---|---|---|
| Opening the project for the first time | 2.9 s | 2.9 s | 15.3 s |
| Analysing the song | 11.4 s | 3.9 s | 16.0 s |
| Opening it again | 0.9 s | 0.9 s | 9.9 s |
| Most memory used | 1.4 GB | 1.4 GB | 3.0 GB |
| Cache on disk | 348 MB | 348 MB | 887 MB |
| Added to the project folder | 21 KB | 18 KB | 31 KB |

- **Questions after that are quick.** An agent's reads took 0.5 to 16 ms on the first song and at most 37 ms on the second.
- **The answer was the same in every run.**
- **Apple's helper is a separate process:** 4.6 s and 5.3 s of the analysis, with up to 650 MB of its own.
- **The Mac was not idle.** Another program was rendering, and 60 to 83 % of the processor was free, below the script's bar of 85 %. Runs of the same step still differed by at most about 5 % when opening for the first time and analysing, so read these as slightly high.

## What this does not show

- **Metal is not covered, and this is closed.** No metal song with aligned stems and a free licence was found. The industrial rock song is the nearest. Dense double-kick drums may well be told at half or double speed; the tempo's `alternatives` name the other.
- **Sections on five songs were marked from stem levels, not heard.** They count for less.
- **Windows was not measured.** Every figure here comes from one Mac, and the engine does not build on Windows yet. Apple's analysis does not exist there.
- **The download was tried on two systems only.** On 2026-12-29 the packaged app, signed for testing only, analysed a made 48-second song on macOS 27 (beats from Beat This!, sections and key from Apple) and in a virtual Mac on macOS 26.6 (beats from Beat This!, sections and key from the engine, each with the reason). `tools/ci/check-song-analysis.py` repeats this. The build on GitHub's machines has not run yet.
- **Whether a scene looks better for it.** The next real scene made to music is the judge.
