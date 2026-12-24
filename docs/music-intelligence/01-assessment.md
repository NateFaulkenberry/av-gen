# Music intelligence, part 1: what AV Gen has today

Stage 1 assessment. Base: main `cadd00261`. Everything here comes from reading the code, the docs and earlier reports. Nothing was built or run, so statements about speed and accuracy are quoted from earlier measurements and labelled as such.

## The conclusion

**AV Gen already measures far more about a song than its agents can see.** It analyses the whole file, tracks the beat, finds sections, measures every stem and caches the results. But the agent's audio tool returns only the instant under the playhead.

So the first job is to expose what exists, compare stems with each other, and teach agents to use it. That needs no new library and no AI model. Four gaps matter most:

1. **No agent tool returns the song as a whole**: no feature timelines, no stem comparison, no way to ask about a range.
2. **Sections are only found when the Studio's sequence panel is drawn.** An agent importing a song without that panel gets none.
3. **Beatless music gets no structure at all.** Section detection refuses a track with fewer than 8 beats, which rules out much ambient music.
4. **Art direction is not written down anywhere an agent can reliably read.** An agent cannot respect a direction it is never given.

## What exists

### Whole-song analysis (the mix)

| Capability | State | Where |
|---|---|---|
| Loudness, peak, five frequency bands, brightness, spectral change, stereo width, onsets with strength and register | Every hop (93.75 a second at 48 kHz) for the whole file | `src/analysis/analyzer.hpp`, `src/analysis/analysis_track.hpp` |
| Beat grid | Whole-file, follows tempo changes, 60 to 200 BPM, one confidence for the file | `src/analysis/beat_tracker.*` |
| Downbeat and phrase length | Estimated. Beats per bar is **not** estimated; it defaults to 4 and a person can set it. The code says why: consumers are written for 4/4 | `src/analysis/meter.hpp:37`, `:86-89` |
| Sections: boundary, function, repetition group, separate confidences | Works from beats, chroma and timbre. Needs 8 beats | `src/analysis/structure.cpp:465-504`, `:627` |
| Summary of any time span: energy, onset rate, brightness, band levels, width | Exists for any span, exposed only per section | `src/analysis/span_profile.hpp:54` |
| Timbre: tonalness, harmonicity, dissonance and others | Whole track, mix only, only when the project has a `sonic` block | `src/sonic/timbre.hpp:40-62`, `src/app/engine.cpp:6344` |
| Builds, drops, breaks, impacts | Causal events for playback | `src/signals/musical_events.*` |

The structure code deliberately has no "tension" value because nothing in the audio defines one (`src/analysis/structure.hpp:130`). That honesty is worth keeping.

### Stems

| Capability | State | Where |
|---|---|---|
| Per stem, every hop: level, peak, onsets and register, brightness, width, five bands, beat strength, a 64-band spectrum row | Yes, held for the whole song | `src/analysis/stem_analysis.hpp` |
| Role: drums, bass, synth, vocal, other | Stated by the artist, never guessed | `src/audio/source_role.hpp` |
| Check that the stems add up to the mix, with lag per stem | Yes | `audio::checkStemSet` (ADR-1632) |
| Pitch, chroma, key, timbre or structure per stem | No | |
| Comparison between stems | No | |

An earlier classifier that named kick, snare and hat was removed, because every real closed hat also fired the snare class (ADR-1784). The lesson applies here: describe what a sound does before claiming what it is.

### Signals, feeds and caching

- **Several onset sources at once already work.** Every stem publishes its own signals as `stem.<key>.*`, usable directly in modulation routes.
- **Feeds are already writable by agents**, through `document.patch` on the project's `/feeds` block (`src/api/document_tools.cpp:935`, ADR-2397). It is undoable and is what the Studio's Audio tab uses. The gap is that no tool or skill says so and nothing checks the values in musical terms.
- **The cache is ready for more.** It is keyed by file content, every parameter and the analyser version, has a size cap, and accepts new kinds of result (`src/analysis/analysis_cache.hpp`, ADR-3071).
- **A background job system exists for agent tools**, with progress and cancel (`src/api/cpu_jobs.hpp:85`).

### What agents can call

| Tool | Returns | Limit |
|---|---|---|
| `audio.get_analysis` (`src/ai/engine_tools.cpp:5766`) | The frame at the playhead | One instant |
| `audio.get_feeds` (`:5888`) | Current feeds, tempo override, beat anchor | Read only |
| `audio.import_stem`, `list_stems`, `remove_stem` (`:5933`, `:6163`, `:6189`) | Stem management | Import blocks the engine's main thread while it analyses |
| `sequence.get_state` (`:5613`) | Shots, section markers, nearby beats | Only what was already detected |
| `director.inspect_scene` (`src/ai/director_tools.cpp:128`) | Sections with measured profiles, meter | Mix only |
| `director.propose_reactivity` (`:253`) | A default reactivity plan | Knows the scene catalogue and sections, not the stems or the art direction |

Two descriptions are out of date: they still promise kick, snare, hat and clap detection (`director_tools.cpp:132`, `:255`).

### Skills and roles

The Studio has an orchestrator, an engine agent and an art agent. Read-only audio tools already reach all three. Skills cover art apps and scene authoring; none covers music. **The orchestrator, which makes the creative decisions, preloads no skill**, so a new skill needs a deliberate route to it.

### Evaluation

The Audio Response Lab (`docs/audio-response-lab.md`, `tools/audio_lab/`) generates seven kinds of synthetic fixture with exact truth and scores onsets and beats. Earlier reports give beat-grid scores of 0.93 to 1.00 on those fixtures, and onset recall of 0.88 on the adversarial one. A 72 BPM fixture was read as 144 BPM, with a low confidence of 0.17 (`docs/prototypes/beat-clock/02-report.md`, `docs/prototypes/audio-response-lab/03-final-report.md`).

**Sections, key, events and stem relationships have never been scored against known truth.** Nobody can currently say how good AV Gen's section detection is.

### Evidence that the approach works

An agent has already done this job by hand once. Given three stems of a commercial track, it wrote its own analysis scripts and worked out the drum pattern, the bass line, the likely key, stem entrances and an arrangement map, which then shaped a scene. Studio agents have no shell, so they cannot repeat it. The new tools should make that work routine.

## Gaps against the brief

| Wanted | Today | Needs a new dependency? |
|---|---|---|
| Whole-song overview | Data exists, no tool | No |
| Feature timelines, mix and stems | Data exists, no tool | No |
| Sections without the UI | UI only | No |
| Structure for beatless music | Refused | No |
| Stem comparison | Missing | No |
| Offline musical events with evidence | Playback events only | No |
| Key and chroma over time, mix and stems | Chroma is computed inside structure detection | No |
| Loudness in standard LUFS units | Missing | Small library (libebur128), or our own code |
| Time signature | Not estimated, consumers assume 4/4 | Maybe; larger change |
| Chords, melody transcription | Missing | Yes, to be tested |
| Sound-family tags | Missing | Yes, or Apple's built-in classifier |
| Descriptions in words | The agent can write them from evidence | No. An audio model is a separate trial |
| Typed way to set feeds | Generic patch only | No |
| Art direction agents can read | Missing | No |

## Feature taxonomy

Every value an agent receives should say which of these it is.

| Kind | Meaning | Examples | How it is reported |
|---|---|---|---|
| **Measured** | A defined calculation on the audio | Loudness, bands, brightness, width, onset times, stem activity | Value and unit |
| **Estimated** | An algorithm's best answer, can be wrong | Tempo, downbeat, sections, key, builds, who leads whom | Value, confidence, evidence, alternatives |
| **Model-provided** | Output of a trained model | Instrument activity, tags, embeddings | Model and version, score if given |
| **Interpreted** | Judgement in words | "restless", "the bass answers the lead" | Written by the agent, citing evidence; never stored as fact |
| **Stated by a person** | The artist said so | Stem roles, corrected sections, tempo override | Always wins over the rest |

| Feature | Kind | Status |
|---|---|---|
| Level, bands, brightness, width, onsets | Measured | Already present |
| Stem activity, entrances and exits, density | Measured | New, from existing data |
| LUFS loudness | Measured | New |
| Beats, downbeat, sections, repetition | Estimated | Present; sections need a new trigger |
| Key, harmonic change rate | Estimated | New, from existing chroma |
| Builds, drops, breaks as a song-wide list | Estimated | New, extends existing events |
| Stem lead and lag, call and response, masking | Estimated | New |
| Mood, tension, character | Interpreted | Agent's words only |

## Platforms

The engine builds only on Apple Silicon Macs today; Windows is listed as not built yet (`docs/build.md`). So Windows results are not possible for the engine, only for separate models. New C++ code should still stay portable.
