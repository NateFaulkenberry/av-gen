# Music intelligence, part 3: the plan

## One-page summary

**What we build first.** AV Gen already measures the whole song and every stem, but agents see only one instant. The first milestone opens that up: a song overview, timelines, stem comparison, section detection an agent can start itself, and a simple way to set feeds. It needs no new library, model or download.

**What we test alongside it.** Apple's built-in music analysis, Beat This! for beats, and Basic Pitch and CLAP for notes and similarity. Apple's comes first, because the owner is curious about it. AI models that describe music get one short trial at the end at most.

**How we know it works.** A test set of 16 songs: 8 that we generate, where the truth is exact, and 8 real ones with stems. Larger annotated collections add scores for single questions such as key.

**What agents learn.** Two skills: one for investigating music, one for turning findings into choices that fit the scene. A short written creative direction in each project gives the second skill something to obey.

### Order of work

| Milestone | Result | New dependency |
|---|---|---|
| M0 | Test set and baseline scores for today's analysis | Evaluation tools only |
| **M1** | **Agents can see the whole song and all its stems** | None |
| M2 | Musical events, key, and structure for beatless music | libebur128 (small, MIT) |
| M3 | The two skills and the creative direction record | None |
| M4 | Trials of Apple's framework and the open models; adopt only what wins | Decided by results |
| M5 | Whole workflow tested, documented and ready | None |

M0 and M1 run side by side. The work is split into packages for up to three helper agents; see "Work packages".

### Decisions taken, with reasons

1. **Expose before adding.** The largest gap is access, not analysis.
2. **16 core songs, not 20 to 30.** Each one is there to measure something specific.
3. **Our own analysis stays the main source.** It is what playback uses, so what agents read matches what viewers see. Other providers only add to it.
4. **libebur128 is adopted**: small, MIT, standard loudness.
5. **Essentia is left out**, including for testing. Its licence does not fit the product, and librosa and Beat This! can act as the second opinion.
6. **Apple's framework, if it wins, is an optional helper.** AV Gen keeps working on macOS 26 without it.
7. **No "ask the music a question" tool for now.** The agent can reason over evidence it can check.
8. **Moods and tension are written as the agent's interpretation**, never returned as measurements.
9. **Creative direction is a short text block in the project**, editable by the owner.
10. **Non-commercial test sets only score results.** Thresholds are set on generated and commercially usable music.

### What is left for the owner

| Question | Why it is yours | If you do nothing |
|---|---|---|
| Request access to Sanidha or MedleyDB? | Both need a request in your name | We go without; the plan does not depend on them |
| Ship a dependency whose licence restricts the product? | Affects selling AV Gen later | We ship none. None is proposed |
| Pay for anything? | Your money | Nothing in the plan costs money |

Two things would help but block nothing: listening to a few test songs to check my section markings, and choosing between pairs of creative plans in M5.

### Downloads for Stage 3

All go to `~/Documents/GitHub/av-gen-music-lab/`, outside the repo, with source, version, licence, size and checksum in a manifest. The disk has 206 GB free.

| Item | Size | Licence | Source |
|---|---|---|---|
| Three songs from "Everything is Free" | 1.34 GB | CC0 | [Artist's repository](https://github.com/ichbinsoftware/everythingisfree) |
| JazzSAMBA, the part with the 5/4 song | 10.8 GB | CC BY-NC-SA 4.0 | [Zenodo](https://zenodo.org/records/24626406) |
| mshoxxDB | 0.63 GB | CC BY-NC-SA 4.0 | [Zenodo](https://zenodo.org/records/19599752) |
| The Spheres, stereo part | 2.8 GB | CC BY-SA 4.0 | [Zenodo](https://zenodo.org/records/17347681) |
| "Living Room Floor" | 0.63 GB | CC BY 3.0 | [archive.org](https://archive.org/details/living-room-floor-mike-vasas-full-song-multitrack) |
| "Ghostly Ambience" | 0.06 GB | CC BY 3.0 | [ccMixter](https://ccmixter.org/files/doxent/56604) |
| Candombe | 0.66 GB | CC BY 4.0 | [Zenodo](https://zenodo.org/records/6533068) |
| Tiny AAM | 0.17 GB | CC BY 4.0 | [Zenodo](https://zenodo.org/records/6771120) |
| GiantSteps+ key set | 0.86 GB | CC BY-SA 4.0 as marked | [Zenodo](https://zenodo.org/records/4153506) |
| Beat This!, both sizes | 0.09 GB | MIT | [Project](https://github.com/CPJKU/beat_this) |
| Basic Pitch | under 1 MB | Apache-2.0 | [Project](https://github.com/spotify/basic-pitch) |
| CLAP music | 0.78 GB | Apache-2.0 | [Hugging Face](https://huggingface.co/laion/larger_clap_music) |
| Python tools: librosa, mir_eval, PyTorch, ONNX Runtime | Not measured | Permissive; checked again on install | PyPI |

That is about 19 GB before unpacking and the Python tools, inside the 60 GB limit. MOSS-Music was on this list and has been removed: it is too large for the one short trial that remains, and its code licence is unclear.

---

## Architecture

```
song + stems
     |
existing whole-file analysis (unchanged)  ---->  live signals, feeds, playback (unchanged)
     |
song intelligence: summaries, stem comparison, events, key      <- background job, cached
     |        ^
     |        optional providers: Apple helper, Beat This!, others  <- separate process
     |
agent tools  ->  analysis skill  ->  direction skill + creative direction  ->  routes, feeds, shots
```

- **It reads finished analysis.** It never runs in the audio callback or the render thread, and playback never waits for it.
- **It lives in a new folder, `src/music/`**, as plain C++ that takes tracks in and returns results. The Studio and headless runs use the same code.
- **Work runs as background jobs** using the existing `startCpuJob`, with progress and cancel.
- **During a live show**, tools return cached results only and refuse to start new analysis.
- **Models run in a separate process.** If one crashes or is missing, the engine carries on and the result says that provider is unavailable.

### Data model

Each estimated value carries the same fields, so an agent can judge it:

| Field | Meaning |
|---|---|
| `kind` | `measured`, `estimated`, `model`, or `stated` by a person |
| `source` | For example `engine`, `apple`, `beat_this`, with version |
| `confidence` | 0 to 1, or `null` when the source gives none |
| `basis` | The evidence in short: which stems, which values |
| `alternatives` | Other plausible answers, such as half tempo |

Our present confidences are rule-based margins, not probabilities. M0 measures how often each level is right, and the documentation will say so.

### Where results are kept

| What | Where | Why |
|---|---|---|
| Timelines, chroma, comparisons, model output | The existing per-user cache, as new kinds | Large, can be recomputed |
| Sections a person corrected | The project, as today | A person's edit always wins |
| Creative direction | The project | Small, belongs to the piece |
| The agent's reading of the song | The project, marked as interpretation, with the analysis version it was based on | Saves redoing it; can be flagged when out of date |

The cache key already covers file content, settings and analyser version, so a changed stem recalculates only what depends on it.

## Proposed tools

Few tools with clear limits, because every tool takes room in an agent's context. Names and shapes are proposals, and the values in the examples are invented. All are read-only except `audio.set_feeds` and `project.set_creative_direction`; `audio.analyze_song` starts a job but changes no document.

### `audio.analyze_song` (M1)

Starts the background job that finds sections and builds summaries. Returns at once if cached.

```json
{ "include": ["structure", "stems"] }
```
```json
{ "jobId": "cpu-12", "status": "running", "cached": ["stems"] }
```

### `audio.get_song_overview` (M1)

The first thing an agent calls.

```json
{}
```
```json
{
  "durationSec": 214.0,
  "tempo": { "bpm": 124.0, "kind": "estimated", "source": "engine", "confidence": 0.81,
             "alternatives": [62.0] },
  "beatsPerBar": { "value": 4, "source": "default", "note": "assumed, not detected" },
  "sections": [
    { "id": "s3", "label": "drop", "start": 61.9, "end": 92.9, "confidence": 0.64,
      "group": "B", "occurrence": 1, "energy": 0.83,
      "activeStems": ["drums", "bass", "lead"] }
  ],
  "stems": [
    { "key": "bass", "role": "bass", "activeShare": 0.58, "firstEntry": 30.9,
      "onsetsPerSec": 3.9, "brightnessHz": 310 }
  ],
  "unavailable": [ { "what": "key", "reason": "not analysed yet" } ]
}
```

### `audio.get_timeline` (M1)

Named features over a range, for the mix or any stems. It caps the number of points and reports how values were combined, so short peaks are not hidden.

```json
{ "sources": ["mix", "stem.bass"], "features": ["level", "onsetRate"],
  "start": 60, "end": 94, "resolution": "bar" }
```
```json
{ "times": [61.9, 63.9], "unit": "bar",
  "series": [ { "source": "stem.bass", "feature": "level", "aggregate": "mean",
                "values": [0.42, 0.71], "max": [0.60, 0.93] } ],
  "truncated": false }
```

### `audio.compare_stems` (M1)

```json
{ "stems": ["bass", "drums"], "start": 61.9, "end": 92.9 }
```
```json
{ "pairs": [ {
    "a": "drums", "b": "bass",
    "together": { "share": 0.72, "expectedByChance": 0.31 },
    "typicalLagMs": 12, "lagSpreadMs": 6,
    "sharedBands": ["bass"],
    "summary": "bass onsets usually land with drum onsets",
    "kind": "estimated", "confidence": 0.77 } ],
  "contrasts": [ { "stem": "bass", "what": "enters", "at": 61.9 } ] }
```

It reports coincidence against chance, not cause. Two parts on the same grid line up without either following the other, and the answer must make that visible.

### `audio.find_events` (M2)

```json
{ "types": ["build", "drop", "entrance", "exit", "break", "silence"], "minConfidence": 0.5 }
```
```json
{ "events": [ { "type": "build", "start": 54.2, "end": 61.9, "confidence": 0.70,
    "basis": ["onset rate up 2.1x", "brightness up", "bass absent"],
    "stems": ["riser", "snare"] } ] }
```

### `audio.compare_sections` (M2)

Answers "what is different in the second chorus?"

```json
{ "a": "s3", "b": "s7" }
```
```json
{ "changes": [ { "what": "stem enters", "stem": "strings" },
               { "what": "brightness", "from": 2100, "to": 2900, "unit": "Hz" } ],
  "unchanged": ["tempo", "bass pattern density"] }
```

### `audio.set_feeds` (M1)

A checked, undoable way to choose sources, built on the existing project change path. It rejects an unknown stem and returns what is now in effect.

```json
{ "hits": "stem.drums", "levels": "audio", "beat": "stem.drums" }
```
```json
{ "applied": { "hits": "stem.drums", "levels": "audio", "beat": "stem.drums" },
  "previous": { "hits": "audio", "levels": "audio", "beat": "audio" } }
```

### `project.set_creative_direction` (M3)

Writes the direction block described below. The project summary returns it, so no extra read tool is needed.

```json
{ "world": "A flooded glass forest at night", "movement": "slow, tidal", "avoid": ["strobing"] }
```
```json
{ "applied": true, "author": "agent draft" }
```

M1 also corrects the two outdated tool descriptions.

## The two skills

**`audio-analysis`** teaches an order of work: overview first, then sections, then stems, then only the ranges that matter. It teaches agents to separate measured, estimated and interpreted; to check surprising findings another way; and to say "I can't tell". It ends in a short written reading of the song.

**`audio-visual-direction`** starts from the scene, not the music:

1. Read the creative direction, the scene and what already moves.
2. Pick the three to five musical moments that matter most to this scene.
3. Give each a response in the scene's own vocabulary, at the right scale.
4. Say what will **not** react, and why.
5. Set feeds and routes, then check against playback.

**Creative direction record.** Short text fields in the project: the world, its mood and story, its visual language, how it should move, what to avoid. If it is empty, the agent drafts one from the scene and marks it as its own draft.

**Reaching the right agent.** The orchestrator makes creative choices but loads no skill today. It will get a short pointer in its role text, and be able to load both skills when music matters. The engine agent preloads them. Skills refer to tools by name and never repeat value ranges.

## Evaluation suite

It extends the Audio Response Lab rather than replacing it.

### The 16 core songs

**Eight generated songs.** A deterministic script writes stems, mix and a truth file. The script and truth files live in the public repo; the audio is regenerated when needed. We make them, so they carry no restriction.

| # | Song | What it proves |
|---|---|---|
| G1 | House, 124 BPM, with stem entrances, a build and a drop | Everything in a simple case |
| G2 | Ambient: no drums, no beat, long silences | Structure without a grid; admits there is no tempo |
| G3 | 7/8 | Does not claim 4/4 with confidence |
| G4 | Three against four between two stems | Polyrhythm in stem comparison |
| G5 | Tempo ramp and a key change | Tracks change over time |
| G6 | Bass follows kick by a known delay, call and response, and a **decoy** pair that shares only the grid | Who relates to whom, and when nobody does |
| G7 | Two choruses that differ by one added layer | Section comparison |
| G8 | Traps at 72 BPM: a riser with no drop, noise bursts, a fade-out, a harmony change at constant loudness | False alarms, half and double tempo |

**Eight real songs with stems.**

| # | Song | Truth we have | Use |
|---|---|---|---|
| R1 | "Sodium", 140 BPM, 28 stems | Tempo, key; the build and riser stems show where builds are | Tuning |
| R2 | "Potassium", 90 BPM, 19 stems | Tempo, key | Tuning |
| R3 | "Lithium", 124 BPM, 38 stems | Tempo, key | **Held back until the end** |
| R4 | "Take Five" from JazzSAMBA, 5/4 | Bars, chords, sections, soloists | Score only |
| R5 | One mshoxxDB piece, chosen after reading its metadata | MIDI per melodic stem, metre | Score only |
| R6 | One movement from The Spheres | To be marked | Orchestral |
| R7 | "Ghostly Ambience" | To be marked | Ambient |
| R8 | "Living Room Floor", 124 BPM | Tempo; the rest to be marked | Band |

**Larger sets for one question each:** the rest of mshoxxDB for tempo and notes, JazzSAMBA for sections, Candombe for beats, GiantSteps+ for key, Tiny AAM for a mixture.

**Marking the rest.** Entrances and exits come from the stems themselves by a fixed loudness rule, and only the mix is given to the method being tested. I mark sections from stem activity and spectrograms before seeing any detector's answer. I can't listen, so these are labelled "read, not heard" and count for less until someone listens.

### What is scored

| Capability | Measure | Comparison |
|---|---|---|
| Beats, downbeats | F-score at 70 ms, plus whether the tempo is half or double | Engine, librosa, Beat This!, Apple |
| Sections | Boundary F-score at 0.5 s and 3 s; repeats grouped correctly | Engine, Apple |
| Key | Exact, and standard weighted score | Engine, librosa, Apple |
| Events | Precision and recall within one bar; false alarms on G8 | Engine |
| Stem activity | Overlap with truth | Engine, Apple |
| Stem relationships | Correct pairs and lag error on G6; the decoy must not be reported | Engine |
| Confidence | How often each level is right | All that give one |
| Cost | Time and peak memory a song | All |

Every report lists failures with an explanation. The generated songs run as a regular test; real songs run on demand because their audio is not in the repo.

### Creative quality

Three songs, three contrasting scene directions, and three conditions: real analysis, no analysis, and **analysis of the wrong song**. If plans made from the wrong song seem just as good, the analysis is not helping. Reviewers see plans without knowing the condition. Automated checks cover only facts: do the cited moments exist, does the plan break a stated "avoid". Taste is left to people.

## Stage 3 experiments

| | Question | Adopt if |
|---|---|---|
| E1 | How good is today's analysis? | Baseline for the rest |
| E2 | Is Apple's framework better, on mixes and on single stems? First look during waves 1 and 2, wide trial after the targets are fixed | Clearly better on real songs in at least one capability, and stable when repeated |
| E3 | Does Beat This! beat our grid, including 5/4 and Candombe? | Clearly better downbeats with no loss on beats |
| E4 | Does Basic Pitch give useful notes on melodic stems? | Good enough against mshoxxDB MIDI to state contour and range |
| E5 | Does CLAP find repeats we miss? One quick pass | Clearly better at repeats |
| E6 | Can an audio-language model add true facts? One small model, at most three songs, no tuning and no follow-up | Not adopted from this trial. Skipped if no small model has a clear licence |

"Clearly" is fixed as a number in [04-targets.md](04-targets.md), after E1 and before the deciding runs, so results cannot move the bar. For E6 I read all model code before running it.

## Milestones and acceptance

**M0, test set and baseline**
- Generated songs rebuild identically from the script.
- Every download is in the manifest with a checksum.
- Baseline scores exist for every row of the table above that today's engine can answer.

**M1, whole-song access**
- With no Studio window open, an agent can import a song and stems and get sections, or a stated reason why there are none.
- Overview, timeline and comparison work on all 16 songs, and say what is unavailable.
- On G6 the true pairs are found and the decoy is not.
- Playback and existing scenes give the same results as before.
- Repeat calls come from the cache; jobs can be cancelled; nothing new starts during a show.
- `audio.set_feeds` can be undone and rejects unknown sources.

**M2, events, key, beatless structure**
- G2 gets sections, marked as found without a beat.
- G8's riser without a drop is not reported as a drop.
- Key and event scores meet targets set after M0 and hold on R3, the held-back song.

**M3, skills and direction**
- Skills name only tools that exist, checked by a test.
- The same song with different directions gives plans that differ for stated reasons.

**M4, providers**
- Each candidate is adopted or dropped on its numbers, and its licence is checked again.
- With every provider removed, everything still works.

**M5, integration**
- The brief's 12-step workflow completes on a song not used before.
- Blind review prefers real analysis to the wrong-song control.
- Documentation, tests and tool catalogue are up to date.

## Work packages for Stages 3 to 5

Up to three helper agents run at once, with me coordinating. Each package owns its files, so two never edit the same one. Most use the default Sonnet worker; the two that need design or creative judgement use Opus.

**Before any helper starts, I write and commit two agreements:** the C++ result types (`src/music/types.hpp`) and the truth-file format (`tools/music_lab/FORMAT.md`). I also add empty source files and their build entries, so nobody else edits the shared build lists. After that, changes to either agreement go through me.

| | Package | Owns | Needs | Done when | Model |
|---|---|---|---|---|---|
| **A** | Generated songs G1 to G8 | `tools/music_lab/generate/` | Agreements | Two runs give identical files; truth passes a format check; a separate check finds the written onsets in the audio | Sonnet |
| **B** | Downloads, manifest, truth for real songs | `tools/music_lab/real/`, the lab folder | Agreements | Every item has licence and checksum; all eight real songs load with matching stems; no third-party file in git | Sonnet; I mark the sections |
| **C** | Scorer, reports and baseline (E1) | `tools/music_lab/score/`, a small engine export tool | A for its first run, B for the full one | Perfect answers score 1.0, shuffled ones score low; baseline report exists | Sonnet |
| **D** | Overview, timeline and stem comparison as a library | `src/music/overview.*`, `timeline.*`, `compare.*` and their tests | Agreements; A for tests | Correct on hand-made tracks; G6 pairs found, decoy not | Sonnet; I design the chance test |
| **E** | Background job, headless sections, caching | `src/music/song_job.*` and its tests | Agreements | Sections without a window; cancel works; second call comes from the cache | Sonnet |
| **F** | Agent tools and feeds, corrected descriptions, tool catalogue | `src/ai/music_tools.*`, `src/ai/engine_tools.cpp`, `src/ai/director_tools.cpp`, `schemas/tool-catalogue.json` | D, E | Each tool tested through the real tool path; limits, undo and show refusal tested | Sonnet |
| **G** | Events, section comparison, key, beatless structure, LUFS | `src/music/events.*`, `harmony.*`, `loudness.*`, `src/analysis/structure.*` | C, D | M2 criteria; existing structure tests still pass | Sonnet; I set the rules |
| **H** | Provider trials E2 to E5, then E6 if it is worth it | `tools/music_lab/providers/` | B, C | A score, time and memory figure for each, and a written adopt or drop | Sonnet |
| **I** | Skills and creative direction record | `resources/studio-plugin/skills/`, `src/ai/studio_plugin.cpp`, `src/ai/context.cpp`, `src/ai/agent_roles.cpp`, the project direction block | F | M3 criteria | **Opus** |
| **J** | Creative comparison: three songs, three scenes, three conditions | `tools/music_lab/creative/` | I | Plans produced blind and ready to review | **Opus** |

**Suggested waves**

| Wave | Side by side | Then |
|---|---|---|
| 1 | A, B, E | I check all three and merge them into this branch |
| 2 | C, D | Baseline read; targets fixed |
| 3 | F, G, H | M1 finished with F; M2 with G. G's new tools are added to F's files after F merges |
| 4 | I | M3 |
| 5 | J, plus adopting any provider that won | M4 and M5; I run the full workflow and write the docs |

**Rules every helper gets**

- Own worktree and own build folder. Build with `ninja -j6`, and only one full build running at a time across the team.
- Take the shared GPU lock, after reading its header, for GPU work and full test suites, including CPU ones.
- Never touch the owner's checkout, projects or settings, or any process it did not start.
- Never commit or upload third-party audio, weights or datasets, private names or personal paths. No pushes.
- Treat downloads as untrusted; read any model code before running it.
- Report what was run and what was not.

I check each result myself before reporting it: read the change, rerun its tests, and compare scores with the baseline. New decision records need a number range from the coordinator.

## Risks

| Risk | Response |
|---|---|
| Agents trust weak estimates | Every value carries kind, confidence and basis; skills teach checking |
| Too much data fills an agent's context | Overview first, capped timelines |
| Everything reacts to everything | The direction skill requires a list of what stays still |
| Better on test songs only | One song held back; real songs count separately |
| Apple's framework changes or disappoints | Optional helper, never the only source |
| Memory use grows with more per-stem analysis | Measure in M0, store summaries instead of raw frames |
| 4/4 assumption gives wrong bars in odd metre | Say when metre is a default; let a person set it |
| Helpers' work does not fit together | Agreements first, one owner per file, merge after each wave |

## Where I disagree with the brief

1. **Per-stem feeds are not missing.** Agents can already write them. They need a clearer tool and guidance.
2. **20 to 30 fully annotated songs is too many to start.** Sixteen chosen for a purpose will teach us more.
3. **An audio-language model should not be central.** Evidence that agents can check beats fluent descriptions that may be wrong.
4. **"Tension" and "mood" should not be measurements.** The agent may say them, with reasons.
5. **Naming instruments automatically is risky.** We removed one such classifier already. Use the artist's stem names and roles first.
6. **Detecting time signature is a bigger job than it looks.** Much of the engine assumes 4/4. The plan makes it honest first and leaves full support for later.

## Not verified yet

- Speed and memory of every model on this machine.
- Stem contents of Tiny AAM and "Ghostly Ambience", and the drum content of the 5/4 recording.
- What key and section scores our own analysis reaches.

## Closed on 2026-12-25

The owner decided to finish without chords, melody and time signatures such as 5/4 and 7/8, and without an "Analyze song" button for now (ADR-3212). Results are in [05-evaluation.md](05-evaluation.md).

Two smaller items were closed on 2026-12-29. **The agent's own reading of a song is not saved** in the project: the stored analysis and the conversation have been enough, and a saved opinion would go out of date without anyone noticing. **Metal stays untested**, because no song that may be used was found.
