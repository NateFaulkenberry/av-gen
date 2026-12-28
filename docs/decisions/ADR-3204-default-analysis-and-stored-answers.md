# ADR-3204: Which analysis answers for a song, and how the project keeps the answer

Status: accepted

## Context

Three sources can say where a song's beats, bars, sections and key are: the engine, Apple's MusicUnderstanding (macOS 27
and later) and the Beat This! model. On songs with known answers Apple is better at sections and key and no better at
beats, and it invents beats in music that has none; Beat This! is better at beats and much better at bar lines. Neither
is on every Mac, neither is exact, and either may change its answer with an update. A project must play, seek and render
the same everywhere, for as long as it exists.

## Decision

**The order.**

| Answer | First | Else |
|---|---|---|
| Beats, bar lines, beats per bar | Beat This! | the engine |
| Sections (where they start) | Apple | the engine |
| Section labels, groups, energy | the engine, over whichever sections were chosen | |
| Key and key changes | Apple | the engine |
| Everything else | the engine | |

Apple's beats are never used. A provider that is missing, fails, times out or answers nothing is passed over with its
reason in the job's result and the log; there is no dialog.

**The answer is chosen once and stored.** The background job `audio.analyze_song` asks the sources and keeps each raw
answer in the analysis cache, keyed on the decoded audio and the source's version. It changes nothing in the project.
`audio.use_analysis` writes the chosen answers into the project as one undoable step: the block `songAnalysis`, holding
the song's content hash and, for beats, sections and key, the source, its version, a confidence, what the confidence
rests on, and the values themselves. An answer from the engine is written the same way, so a later engine cannot change
it. Creating a project with music in Studio does both; nothing else does either unasked.

**What reads it.** With a block whose hash is the loaded song's, the beat clock's grid is the stored beats. The order is:
the person's manual beat clock, then the stem `feeds.beat` names, then the stored beats, then the engine's. Sections:
the project's own section timeline and structure, then the stored ones, then the cache. With no block, or a block for
other audio, everything is as it was before this record: existing projects do not change.

**Hash.** Of the decoded song's samples, rate and channel count alone. Not `Engine::trackKey()`, which also covers the
analyser's version and settings and so changes between app versions.

**Beats per bar** is used when Beat This! says 3 or more and is sure (four bars in five agree). A 2 is not used: it is
usually a half bar. Otherwise the engine's 4 stays and is reported as assumed.

**Confidence.** Beat This!: the model's own probability at its beats, halved when the bars disagree. Key: Apple gives
none, so it comes from agreement with the engine's own reading: on 558 GiantSteps+ songs Apple's key was exactly right
89 % of the time where the two agreed and 70 % where they did not (stated as 0.85 and 0.6). Sections: each start's
strength in the engine's own change curve, and for the whole answer the mean of the kept starts' strengths (the basis
text says so; no measured share of boundaries found is stored). These are our measurements of Apple's answers; nothing is trained or tuned on them.

**When it may run.** Only in that background job. Never on open, in playback, or in a live show.

**One model.** The app runs only the official `final0` weights converted at half precision, pinned by checksum. The
manifest's own checksum only shows that a folder is intact. Any other model counts as not available, and the engine's
beats are used. The package carries the model in `share/avgen/models/beat_this`, with its licence beside it, or carries
none of it (`cmake/BeatThisModel.cmake`).

**The stored tempo** is the mean of the regular gaps between beats. The model places beats on 20 ms frames, so the
middle gap alone read 125 for a song at 124.

**Odd metres.** On the generated 7/8 song the model follows the eighth notes (beat score 0.91, the engine 0.66), but its
bar lines are wrong (0.38, the engine 0.13). No bar length is stored, and the overview says that 4 is assumed and why.
Odd metres are out of scope (ADR-3212).

**Audio for Apple** is a temporary WAV of the decoded song, in the system's temporary folder, deleted when the helper
ends. It hears the arrangement the project plays, not only one file of it, and the time origin is ours.

## Amendment, 2026-12-25: Apple's key stays first, against our own rule

The rule for calling a source clearly better (`docs/music-intelligence/04-targets.md`) says no set of ten or more songs
may lose more than 0.02. Apple's key breaks it on one small set, and is kept first all the same:

| Set | Songs | Apple | Engine | |
|---|---|---|---|---|
| GiantSteps+ (electronic) | 572 | 0.84 | 0.70 | weighted key score |
| JazzSAMBA | 50 | 0.86 | 0.63 | weighted key score |
| Beatport | 300 | 0.68 | 0.54 | weighted key score; not used in any earlier decision |
| Tiny AAM (computer-composed) | 20 | 0.605 | 0.660 | weighted key score: a loss of 0.055 |

Three sets of recorded music, 922 songs, gain 0.14 or more. The one loss is about one song in twenty, on music a program
composed. Choosing the engine's key would make the answer worse for nearly everybody to satisfy a rule written to catch
the opposite mistake. The rule itself is unchanged for every other capability.

The Beatport songs were harder than the sets the confidence had been set on: where Apple and the engine agreed, Apple was
exactly right 73 % of the time, not 89 %. So a new analysis states 0.75 and 0.6 in place of 0.85 and 0.6, and the tools tell
older projects' answers the same way (ADR-3211).

## Alternatives considered

- Reading providers' cached answers directly for playback. Rejected: a project's timing would depend on a cache folder
  and on the Mac it is opened on.
- Averaging or voting between sources. Rejected: no evidence it helps, and it makes an answer nobody can explain. The
  one use of two sources is the key's confidence.
- Running it on every import. Rejected: an existing project's beat clock would move under work built on it.

## Consequences

Stored beats add tens of kilobytes to a project. A new analysis of the same song moves anything built on beats, which
is why it is asked for and is one undo step.

## Revisit when

The held-out numbers of the default order change, Apple states confidences of its own, or the engine gains a beat
tracker that beats the model.
