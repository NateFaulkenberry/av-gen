---
id: audio/song-analysis
title: Song Analysis
category: Audio
summary: How AV Gen works out a song's beats, bars, sections and key, where each answer comes from, and how far to trust it.
order: 24
tags: song, sections, key, tempo, bars, analysis, agent, stems
keywords: how does it know the sections; what key is my song; why are the bars wrong; analyse my song again; what is stored in the project; does my music leave my computer; which model finds the beat
related: audio/beats, audio/analysis, start/projects, troubleshooting/audio-and-control
features: subsystem.analysis
---

# Song Analysis

Playback needs one instant of the music at a time. Planning needs the whole song: where it changes, which part does
what, where the big moments are. **Song analysis** works that out once, in the background, for you and for the agents.

Everything runs on your Mac. No music is uploaded, and no account is needed. An agent you ask to use the analysis sees
its numbers and your stems' names, not the sound.

## When it runs

- **New project with music.** AV Gen analyses the song before the first save and stores the answers in the project. If
  that fails, the project is still made, with a notice that says why.
- **An existing project.** Nothing happens by itself. Ask in **Create**, for example *"analyse the song and store the
  result"*. It is one undo step.

It never runs because you opened or played a project, and it will not start during a live show.

## Where each answer comes from

| Answer | First choice | Otherwise |
|---|---|---|
| Beats, bar lines | Beat This!, a small model that ships with the app package | AV Gen's own tracker |
| Where sections start | Apple's music analysis (macOS 27 or later) | AV Gen's own detector |
| Key | Apple's music analysis | AV Gen's own estimate |
| Section names, energy, loudness, events, stems | AV Gen | |

If the first choice is missing or fails, the other is used and the result says so. A copy built from source has no beat
model until you fetch it (`tools/models/fetch_beat_this.py`).

## What the project keeps

The beats, sections and key are stored in the project with their source. The project then plays and renders the same on
another Mac, with or without the model or Apple's analysis, and after an app update. Change the song and the stored
answers are ignored; ask for a new analysis. A new analysis can move work that is timed to beats, so it is never done
for you.

Your own settings always win: a beat you marked, a tempo you typed, a pinned bar 1, or sections you edited.
See [Beats and tempo](help://audio/beats).

## How far to trust it

| Answer | How good it is |
|---|---|
| Beats and bars | Good on steady music in 4/4. Can lock to half or double speed |
| Bars in 3/4 | Right when the model clearly counted three; otherwise four is assumed |
| Bars in 5/4, 7/8 and other metres | **Not detected, and wrong.** AV Gen counts four beats to a bar and warns that it assumed them |
| Sections | Often right to within a few seconds; the names (*verse*, *drop*) are guesses |
| Key | A good guess. The relative key is the usual mistake. Check it by ear |
| Music with no beat | May still get a tempo. The analysis warns when the beat does not look steady |

Each answer has a **confidence** from 0 to 1. At 0.8 or more it was right at least four times in five on test songs that
were not used to set it. Below that, check before you build on it. Only the beat model's beats and bars, and the
statement that the beat is steady, reach 0.8. Sections and keys never do, because on test songs they did not earn it.

**Not detected:** chords, melody, odd time signatures such as 5/4 and 7/8, instruments, genre and mood. When an agent
calls a passage tense or warm, that is its own reading of the numbers.

## Getting more from it

- **Add stems.** With the parts of the song as separate files, the analysis can say which part enters, leaves or drives
  the rhythm. Export them from one start point, at full length.
- **Name the stems plainly.** Agents rely on your names. AV Gen does not guess what an instrument is.
- **Correct what is wrong.** Fix a wrong beat on the transport bar and a wrong section on the timeline.
