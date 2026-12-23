AV Gen — Music Intelligence & Audio-Visual Creative Direction

Deep Research, Architecture, R&D, Evaluation Suite & Production Implementation

You are tasked with researching, designing, validating and ultimately implementing a substantial expansion of AV Gen’s audio-analysis and agent creative-direction capabilities.

This is an evolution of the existing AV Gen engine and agent ecosystem. Do not approach this as a standalone audio-analysis application, a replacement for the existing audio pipeline, or an opportunity to rewrite existing subsystems.

The objective is to give AV Gen agents the ability to genuinely understand music: its structure, instrumentation, rhythmic behavior, harmonic characteristics, dynamics, mood, arrangement and musical development.

More importantly, agents must learn how to translate that understanding into meaningful audiovisual creative decisions that are consistent with the artistic direction of the scene they are working on.

This project includes:

1. Deep technical and architectural research.
2. Investigation and evaluation of third-party audio-analysis libraries and pretrained music-understanding models.
3. Design of an expanded engine audio-intelligence API.
4. Development of a dedicated audio-intelligence evaluation suite.
5. Development of agent skills for musical analysis and audio-visual creative direction.
6. Integration into the existing AV Gen project, engine and Studio workflows.
7. Comprehensive testing, documentation and production readiness.

Do not jump directly into implementation. Research, investigate the existing codebase, establish the architecture and produce an evidence-backed implementation plan first. Proceed through explicit research, planning, R&D, evaluation and implementation stages.

⸻

1. Project Objectives

1.1 The fundamental capability we’re building

Today, AV Gen can analyze audio sufficiently to expose signals that agents can connect to visual parameters.

It can identify things such as:

* Loudness and energy.
* Frequency-band activity.
* Spectral brightness.
* Onsets and onset rate.
* Beat and tempo.
* Stereo width.
* Per-stem analysis.
* Song sections and timing.

However, this is fundamentally different from understanding music.

We want agents to be able to investigate a track, understand what is happening musically, compare its individual stems, identify interesting musical events and form useful creative interpretations.

An agent should eventually be capable of answering questions such as:

* What is the musical identity of this track?
* What instruments and sound families dominate?
* What makes this track distinctive?
* How does its musical character evolve throughout the song?
* Where are the major builds, drops, breakdowns and transitions?
* What is happening differently between the first and second chorus?
* Which stems are responsible for the rhythmic backbone?
* Which stems provide sustained atmospheric or harmonic content?
* Does the bass follow the percussion or operate independently?
* Where does the arrangement become particularly dense?
* Which sections are rhythmically complex?
* Are there interesting melodic or harmonic developments?
* Which musical events offer opportunities for significant visual changes?
* Which elements are suitable for continuous visual modulation?
* Which events deserve discrete, intentional visual responses?

The desired outcome is not simply more sophisticated audio meters.

It is a system that provides agents with enough musical understanding to make informed artistic decisions.

1.2 Core architectural principle: music intelligence informs scene direction

This is a particularly important requirement.

Audio intelligence must always operate in the context of the scene’s established creative direction and art specification.

Music does not independently dictate the visual language.

For example:

A track might be aggressive, mechanical and industrial, but the scene could be an enchanted bioluminescent forest populated by mythical creatures.

The correct interpretation is not to replace the forest with an industrial environment.

Instead, the agent should investigate how the musical characteristics could be expressed through the existing visual language:

* More energetic movement from existing environmental elements.
* Rhythmic illumination changes using the established color palette.
* Faster movement from existing creatures.
* More pronounced particle activity.
* Carefully timed environmental events.
* Greater contrast between quiet and intense passages.

The musical character should influence the treatment of the established scene, not override its identity.

Every creative recommendation must respect:

* Scene art direction.
* Environment and setting.
* Narrative and storytelling.
* Existing visual motifs.
* Established color palette.
* Material and lighting language.
* Character identities and behaviors.
* Camera and composition.
* Visual hierarchy.
* Existing design restrictions and explicit user instructions.

The system must be capable of recognizing when an audio characteristic does not have an appropriate visual expression within the scene.

Do not force every musical property into a visual effect.

Sometimes the correct creative decision is to leave something alone.

1.3 Separate musical intelligence from live audio processing

Expensive analysis must not enter the real-time audio processing path.

The existing AV Gen audio pipeline remains authoritative for:

* Live playback.
* Real-time signal generation.
* Beat and onset signals.
* Audio feeds.
* Stem routing.
* Modulation.
* Timeline synchronization.
* Scene parameter control.

Extended analysis, machine-learning inference, semantic interpretation, musical descriptions and song-wide comparisons should run asynchronously.

Analysis should happen during import, background processing or explicit agent investigation.

Results should be cached and persisted at the project level.

The system must never introduce unpredictable CPU/GPU workloads into the live playback or rendering paths.

This is particularly important because AV Gen is intended to operate as a live audiovisual instrument as well as an offline scene-generation and rendering system.

⸻

2. Initial Codebase Investigation

Before proposing an architecture, thoroughly investigate the existing implementation.

Do not assume the current audio subsystem works exactly as described in this prompt. Verify the actual code, APIs, data structures, execution paths and agent tools.

Start by examining:

Existing audio infrastructure

* asset.import_audio
* audio.import_stem
* audio.list_stems
* audio.remove_stem
* project.localize_assets
* audio.get_analysis
* audio.get_feeds
* signal.list
* director.inspect_scene
* director.resolve_time
* sequencer.get_state
* sequence.get_state
* modulation.*
* signal.*_source
* field.*
* director.propose_reactivity

Investigate:

* Existing DSP algorithms.
* Existing feature extraction.
* Audio analysis data structures.
* Analysis caching and persistence.
* Stem metadata and roles.
* Stem synchronization and offsets.
* Existing beat/onset detection.
* Existing frequency-band analysis.
* Signal generation and feed selection.
* Agent-facing tool schemas.
* Audio import and processing lifecycle.
* Threading and scheduling.
* Project serialization.
* Existing tests and benchmarks.

Existing agent ecosystem

Investigate:

* The agent orchestration architecture.
* Existing installed skills.
* Scene-authoring skill.
* Art application skills.
* How agents discover and invoke engine tools.
* How skills reference engine APIs.
* How scene art specifications are represented and accessed.
* How project assets and scene metadata are exposed to agents.

Understand how a dedicated audio-analysis skill and an audio-visual creative-direction skill should integrate into the existing system.

Do not introduce a parallel agent architecture.

Existing project and scene representation

Determine how an agent can access the authoritative scene direction.

Investigate whether the existing project already has structured representations of:

* Art direction.
* Scene concepts.
* Environment descriptions.
* Color and material constraints.
* Narrative objectives.
* Character and creature descriptions.
* Camera direction.
* Visual motifs.
* Lighting direction.
* Scene-specific prohibitions.

If some of these exist only in unstructured prompts or documentation, identify that limitation.

Do not automatically invent a new scene specification system. First determine what is already available and propose the smallest appropriate extension if needed.

⸻

3. Deep Research: Audio Analysis Technologies

Conduct a proper investigation of available third-party libraries, algorithms, pretrained models and music-information-retrieval systems.

The goal is to identify the best technical foundation for AV Gen, not to accumulate dependencies.

We have no requirement for automatic stem separation. AV Gen uses bring-your-own-stems workflows. The system must analyze the main mix and any supplied stems independently and in relation to each other.

3.1 Classical audio analysis and music information retrieval

Investigate at minimum:

Essentia

https://essentia.upf.edu/

https://github.com/MTG/essentia

Investigate:

* Spectral descriptors.
* Rhythm and beat analysis.
* Onset detection.
* Chroma.
* Key and scale estimation.
* Chord recognition.
* Harmonic analysis.
* Predominant melody.
* Music segmentation.
* High-level descriptors.
* Existing pretrained models.
* TensorFlow integration.
* C++ integration.
* Runtime and memory requirements.
* Licensing, including AGPL and commercial licensing implications.

Essentia is a particularly interesting candidate for a broad music-information-retrieval foundation.

Do not assume it should be integrated wholesale. Determine which algorithms offer meaningful improvements over the existing engine.

aubio

https://aubio.org/

https://github.com/aubio/aubio

Investigate its onset, beat, pitch, tempo, MFCC and segmentation capabilities.

Determine whether individual algorithms offer advantages over existing AV Gen functionality.

librosa

https://librosa.org/

Investigate it as a research, prototyping and validation reference.

It does not need to become a production dependency.

Additional candidates

Investigate relevant alternatives, including:

* Vamp plugins and music-information-retrieval plugins.
* MARSYAS.
* FFTW where relevant.
* Existing open-source chord and key detection implementations.
* Lightweight instrument and music tagging models.

Identify additional technologies if research suggests better alternatives.

3.2 Musical understanding and audio-language models

This is an especially important area of research.

We want to determine whether pretrained models can meaningfully improve an agent’s ability to understand and discuss music.

Investigate at minimum:

MOSS-Music

https://github.com/OpenMOSS/MOSS-Music

Investigate:

* Music captioning.
* Music understanding.
* Musical question answering.
* Genre and instrumentation.
* Mood and emotion.
* Musical structure.
* Chords and key.
* Long-form audio understanding.
* Instruct versus Thinking variants.
* Model inference requirements.
* Hardware requirements.
* Quantization options.
* Local inference.
* Licensing and commercial suitability.

Determine whether it can analyze:

* Complete songs.
* Individual stems.
* Specific time ranges.
* Short musical events.
* Repeated sections for comparison.

Do not assume that advertised capabilities translate into reliable results on isolated stems.

CLAP

https://github.com/LAION-AI/CLAP

Investigate:

* Audio/text similarity.
* Music-specific checkpoints.
* Instrument and sound-family identification.
* Mood and stylistic classification.
* Semantic tagging.
* Time-window analysis.
* Embedding comparisons.

Determine whether it can support useful musical interpretation beyond generic sound classification.

Music Flamingo

Investigate its long-form musical reasoning capabilities and licensing limitations.

Treat it as a research candidate unless its licensing permits the intended AV Gen deployment.

musicnn

Investigate lightweight music tagging and temporal classification.

Additional models

Research newer and relevant alternatives, including music-specific audio-language models and audio understanding models that can operate locally.

Do not limit the research to these named projects.

3.3 Important model-selection considerations

For every serious candidate, document:

* What it actually does.
* What it does not do.
* Supported input formats.
* Maximum practical input duration.
* Whether it processes full tracks or windows.
* Whether it understands isolated stems.
* Whether it provides time-indexed results.
* Inference speed.
* CPU requirements.
* GPU requirements.
* RAM/VRAM requirements.
* Apple Silicon support.
* Windows support.
* Quantization support.
* Model size.
* Installation complexity.
* Licensing.
* Commercial use restrictions.
* Maintenance and project activity.

Distinguish between:

1. Local inference.
2. Cloud-hosted inference.
3. Hybrid architectures.

AV Gen should not require an external paid API or an internet connection for its fundamental audio-analysis functionality.

Optional cloud services may be investigated, but local analysis should be the baseline architectural assumption.

3.4 Research the limitations of music understanding models

Pay particular attention to:

* Hallucinated instrumentation.
* Incorrect genre identification.
* Incorrect musical structure.
* Inaccurate key and chord descriptions.
* Confusion between perceived intensity and measured loudness.
* Poor temporal localization.
* Inconsistent descriptions of repeated sections.
* Difficulty interpreting isolated stems.
* Poor handling of unusual or experimental music.

We need confidence estimates, evidence and validation rather than unqualified natural-language assertions.

⸻

4. Define the Audio Intelligence Feature Set

Develop a comprehensive feature taxonomy.

Evaluate which features should be calculated deterministically, which can be provided by pretrained models, and which require higher-level interpretation.

At minimum, investigate these domains.

A. Dynamics and energy

* RMS energy.
* Loudness.
* Perceived intensity.
* Dynamic range.
* Crest factor.
* Transient density.
* Sustained energy.
* Energy variation.
* Build-ups.
* Breakdowns.
* Sudden changes.
* Relative intensity between sections.

B. Frequency and timbre

* Spectral centroid.
* Spectral rolloff.
* Spectral contrast.
* Spectral flatness.
* Spectral flux.
* Frequency-band energy.
* Harmonic/percussive characteristics.
* Brightness.
* Low-frequency activity.
* High-frequency activity.
* Timbre variation.

C. Rhythm and articulation

* Beat tracking.
* Beat confidence.
* Tempo.
* Tempo variation.
* Downbeat detection.
* Rhythmic regularity.
* Onset density.
* Rhythmic complexity.
* Syncopation.
* Subdivision activity.
* Repetition.
* Rhythmic variation.
* Percussive versus continuous activity.

Do not assume every track has a conventional beat or a stable tempo.

D. Tonality and harmony

* Key estimation.
* Mode estimation.
* Chroma.
* Chord identification.
* Chord changes.
* Harmonic rhythm.
* Harmonic tension.
* Consonance and dissonance.
* Melodic movement.
* Pitch register.
* Pitch range.
* Melodic activity.

Investigate how reliable these features are on electronic, experimental and nontraditional music.

E. Structure and arrangement

* Intro.
* Verse.
* Chorus.
* Bridge.
* Breakdown.
* Build.
* Drop.
* Outro.
* Instrument entrances and exits.
* Section boundaries.
* Arrangement density.
* Repeated sections.
* Section variation.
* Musical transitions.
* Instrumental passages.
* Significant changes in musical activity.

The system should not rely exclusively on conventional song structures.

F. Instrumentation and semantic identity

* Instrument recognition.
* Sound-family identification.
* Acoustic versus electronic characteristics.
* Organic versus synthetic character.
* Percussive versus sustained sounds.
* Distorted versus clean textures.
* Atmospheric versus rhythmic content.
* Genre tendencies.
* Mood and emotional character.
* Musical identity.

G. Cross-stem relationships

This is a particularly important capability because AV Gen receives individual stems.

Investigate how to measure and interpret:

* Relative energy contributions.
* Rhythmic overlap.
* Onset relationships.
* Frequency overlap.
* Activity correlation.
* Rhythmic independence.
* Stem entrances and exits.
* Changes in stem dominance.
* Relationships between bass and percussion.
* Relationships between melodic and harmonic stems.
* Which stems contribute to different aspects of the overall arrangement.

We want to understand how the components interact, not merely produce independent descriptions of each stem.

⸻

5. Song-Wide Intelligence API

Design an expanded engine API that allows agents to interrogate the entire song.

The existing audio.get_analysis provides a momentary view of the analysis at the playhead. This is insufficient for musical investigation.

We need a persistent, time-indexed analysis representation.

The API design must be consistent with AV Gen’s existing tool conventions, structured errors, undo/transaction requirements and project architecture.

The following are conceptual examples, not mandatory final tool names or schemas.

5.1 Whole-song overview

Potential tool:

audio.get_song_overview

Should expose:

Track-level summary

* Duration.
* Overall energy.
* Dynamic range.
* Average brightness.
* Rhythmic characteristics.
* Tempo and confidence.
* Key and confidence where available.
* Harmonic characteristics.
* General musical identity.
* Instrumentation.
* Mood and stylistic tendencies.
* Detected structure.

Section-level analysis

For every section:

* Start and end.
* Section type or description.
* Average energy.
* Energy variation.
* Brightness.
* Onset density.
* Rhythmic characteristics.
* Arrangement density.
* Harmonic activity.
* Stem activity.
* Significant musical events.

Where available, include semantic descriptions and confidence values.

5.2 Time-indexed feature timelines

Potential tool:

audio.get_timeline

Allow agents to inspect a selected portion of a track at a configurable resolution.

For example:

* Start: 120 seconds.
* End: 180 seconds.
* Resolution: 1 second.
* Features: energy, brightness, onset density, spectral centroid.

Support both mix-level and per-stem queries.

Avoid forcing agents to retrieve entire high-resolution datasets when they only need a summary.

Investigate appropriate resolutions, aggregation methods and data-volume limits.

5.3 Stem comparison

Potential tool:

audio.compare_stems

Allow an agent to compare selected stems over a specific time range.

The objective is to answer questions such as:

* Which stem dominates this section?
* Which stem has the greatest rhythmic activity?
* Which stems enter simultaneously?
* Which stems remain active during the breakdown?
* Does the bass follow the kick?
* Which stem has the most independent rhythmic behavior?
* Which stem introduces the most significant change at the chorus?

Distinguish measurable correlations from actual musical relationships.

For example, correlation between two onset patterns does not necessarily mean one instrument is following the other.

5.4 Musical event detection

Investigate a dedicated event representation.

Potential events:

* Build-up.
* Drop.
* Breakdown.
* Sudden energy increase.
* Sudden energy reduction.
* Instrument entrance.
* Instrument exit.
* Rhythmic transition.
* Major harmonic change.
* Melodic entrance.
* Arrangement-density change.
* Unusual transient event.

Each event should include:

* Timestamp or time range.
* Event category.
* Supporting features.
* Confidence.
* Source (mix, stem or model).
* Explanation where available.

Do not pretend that every event can be detected reliably using deterministic DSP.

5.5 Semantic musical investigation

Investigate whether a model-backed tool is appropriate.

Potential conceptual interface:

audio.ask_about_music

Example questions:

* Describe the musical character of this section.
* What changes between these two choruses?
* What dominates the arrangement during this bridge?
* Describe the development of the track over its duration.
* What makes this bass stem distinctive?

The tool should operate against cached analysis and relevant audio segments.

Avoid repeatedly submitting an entire song to an expensive model for every question.

Investigate a structured intermediate representation that combines model output with existing DSP evidence.

5.6 Stem roles and feeds

The existing stem system assigns roles and exposes feeds, but agents cannot fully control which stems drive beat, onset and response analysis.

Investigate:

* Writable feed configuration.
* Explicit feed assignments.
* Per-stem signal availability.
* Per-purpose source selection.
* Multiple onset sources.
* Different sources for beat, transient and sustained response.
* Validation of role assignments.
* Feed inspection after changes.

Potential conceptual interface:

audio.set_feeds

The agent should be able to assign:

* Kick to major transient events.
* Hi-hat to fine-grained transient activity.
* Bass to sustained low-frequency movement.
* Synth to melodic or atmospheric response.

These are examples, not defaults that should be blindly applied to every track.

Preserve the distinction between musical analysis and live signal routing.

⸻

6. The Audio Intelligence Evaluation Suite

This is a first-class deliverable and should be developed early in the project.

We need a repeatable way to determine whether different analysis algorithms and models actually understand music accurately enough to justify integration.

Do not evaluate models based solely on impressive natural-language descriptions.

Build an evaluation framework that compares results against known musical characteristics, manually annotated reference data and measurable signal properties.

6.1 Evaluation dataset

Build a representative collection of approximately 20–30 tracks initially.

The collection should include:

* Electronic dance music.
* Ambient and atmospheric music.
* Orchestral music.
* Rock and metal.
* Experimental electronic music.
* Polyrhythmic music.
* Music with unusual time signatures.
* Music without conventional percussion.
* Music with significant dynamic variation.
* Music with subtle arrangement changes.
* Tracks with prominent melodic development.
* Tracks with sparse arrangements.
* Tracks with dense arrangements.
* Tracks with multiple interesting stems.

Use properly licensed or public-domain test material.

Because AV Gen uses bring-your-own-stems workflows, the evaluation collection must include tracks with actual corresponding stems.

Create a consistent directory and metadata convention.

Do not distribute copyrighted reference music without appropriate rights.

6.2 Ground-truth annotations

Develop a process for manually annotating selected tracks.

Annotations should include:

* Section boundaries.
* Important transitions.
* Significant energy changes.
* Instrument entrances and exits.
* Major rhythmic changes.
* Notable melodic or harmonic events.
* Distinctive stem characteristics.
* Interesting cross-stem relationships.

Not every property requires exhaustive manual annotation.

Prioritize annotations that allow meaningful evaluation of the most important capabilities.

Record uncertainty where musical interpretation is subjective.

6.3 Evaluation categories

Create separate evaluation groups.

Dynamics

* Energy estimation.
* Relative section intensity.
* Build-up detection.
* Breakdown detection.
* Significant energy changes.

Rhythm

* Beat accuracy.
* Tempo accuracy.
* Onset precision and recall.
* Rhythmic regularity.
* Rhythmic complexity.

Tonality

* Key estimation.
* Chord estimation.
* Harmonic change detection.
* Melodic activity.

Structure

* Boundary detection.
* Section classification.
* Repeated-section identification.
* Arrangement changes.

Instrumentation and semantics

* Instrument identification.
* Genre classification.
* Mood descriptions.
* Timbre descriptions.
* Stem-role identification.

Cross-stem analysis

* Activity comparison.
* Relative energy.
* Rhythmic correlation.
* Instrument entrances.
* Changes in stem dominance.

Creative interpretation

This final category is especially important.

Evaluate whether an agent can:

* Identify meaningful musical opportunities.
* Select appropriate stems.
* Distinguish major events from minor details.
* Avoid excessive reactivity.
* Develop a coherent visual response strategy.
* Respect the scene’s established art direction.
* Preserve narrative and visual continuity.

6.4 Model and algorithm comparison

Implement repeatable evaluations for relevant candidates.

At minimum compare:

* Existing AV Gen DSP.
* Essentia.
* Relevant aubio algorithms.
* Relevant pretrained music-tagging models.
* CLAP.
* MOSS-Music.
* Other promising candidates identified during research.

Where practical, compare results against librosa as a research reference.

Record:

* Accuracy.
* Confidence calibration.
* Temporal precision.
* Processing time.
* CPU utilization.
* Memory requirements.
* GPU requirements.
* Failure cases.
* Performance on individual stems.
* Performance on full mixes.

Separate objective metrics from subjective human evaluation.

6.5 Creative-direction evaluation

Build a second evaluation layer that assesses the actual usefulness of musical interpretation.

Create representative scene specifications with distinct visual identities.

Examples might include:

* An enchanted bioluminescent forest.
* A floating alien city.
* A surreal digital environment.
* A cinematic landscape.
* An abstract cymatic environment.

Give agents identical music intelligence results and different scene art specifications.

Evaluate whether the resulting recommendations appropriately change with the scene.

For example, the same aggressive electronic track should be interpreted differently in an enchanted forest and a futuristic industrial city.

The system should preserve the identity of both scenes.

Evaluate:

* Consistency with art direction.
* Narrative compatibility.
* Visual vocabulary.
* Appropriate use of musical contrast.
* Appropriate scale of visual response.
* Avoidance of generic audio-reactive effects.
* Avoidance of unnecessary visual activity.
* Quality of musical-event selection.

Human review should be part of this evaluation.

Do not pretend subjective artistic quality can be completely reduced to a numerical score.

6.6 Regression and benchmark reporting

The suite must be reusable as new algorithms, models and features are introduced.

Generate reports that allow us to compare:

* Existing engine.
* Proposed DSP improvements.
* Candidate libraries.
* Candidate models.
* Combined approaches.

Include failure examples and explain why a result is incorrect.

The evaluation suite must become part of the ongoing AV Gen development process rather than a disposable R&D experiment.

⸻

7. Agent Skills

Develop two dedicated skills.

They must integrate with the existing AV Agent skill architecture and use actual available engine tools.

Do not create documentation-only skills that describe capabilities the engine cannot perform.

Skill 1: audio-analysis

Purpose: Teach agents how to investigate and understand music.

The skill should cover:

Initial track investigation

* Obtain the whole-song overview.
* Understand the general musical character.
* Inspect the song structure.
* Identify major musical events.
* Understand the available stems.
* Identify analytical gaps.

Stem investigation

* Compare individual stems.
* Understand their musical roles.
* Examine frequency and rhythmic characteristics.
* Identify sustained and transient behavior.
* Investigate cross-stem relationships.
* Distinguish the contribution of each stem to the overall mix.

Temporal investigation

* Inspect specific sections.
* Compare repeated sections.
* Identify builds, drops and breakdowns.
* Examine activity changes.
* Investigate interesting time ranges at finer resolution.

Interpretation

Teach agents to distinguish:

1. Measured signal properties.
2. Algorithmic classifications.
3. Model-generated descriptions.
4. Creative interpretations.

Require agents to communicate uncertainty.

Do not allow semantic model output to override reliable signal-derived evidence without explanation.

Teach agents to ask follow-up analytical questions rather than immediately accepting the first description of a song.

Skill 2: audio-visual-direction

Purpose: Teach agents how to translate musical understanding into deliberate visual decisions.

This skill must explicitly reference the active scene’s creative direction and art specification.

Scene-first approach

Before proposing audio-reactive behavior:

1. Inspect the scene’s established creative direction.
2. Understand its environment and narrative.
3. Understand its visual language.
4. Identify existing visual motifs and behaviors.
5. Identify design constraints and prohibited aesthetics.
6. Understand the intended emotional and visual experience.

Only then investigate how the music can contribute.

Musical-to-visual translation

Teach agents to consider:

* Energy and environmental intensity.
* Rhythmic activity and animation cadence.
* Transients and discrete visual events.
* Harmonic development and color progression.
* Melodic movement and spatial or character movement.
* Musical repetition and recurring visual motifs.
* Arrangement density and visual complexity.
* Builds and environmental escalation.
* Drops and major visual transitions.
* Breakdowns and deliberate visual restraint.

These are conceptual relationships, not mandatory one-to-one mappings.

A musical property does not automatically need a visual counterpart.

Avoiding poor audio-reactive design

Explicitly discourage:

* Connecting every available signal to a parameter.
* Excessive movement.
* Everything pulsing on the kick.
* Random visual effects whenever an onset occurs.
* Overly literal interpretations of genre.
* Arbitrary color changes.
* Constant intensity without musical contrast.
* Visual responses that undermine scene composition.
* Introducing visual elements that contradict the art specification.

Encourage selective, intentional reactivity.

Scene-specific recommendations

The skill must teach agents to express the same musical characteristic differently depending on the scene.

For example:

A strong rhythmic transient might produce:

* A brief bioluminescent illumination event in a forest.
* A mechanical environmental response in a futuristic city.
* A geometric deformation in an abstract environment.
* A synchronized character movement in a narrative scene.

The music provides the stimulus. The scene determines the artistic expression.

Implementation

Agents should be taught to:

* Select suitable stems.
* Configure audio feeds.
* Select appropriate signals.
* Propose modulation mappings.
* Use continuous, transient and structural behavior appropriately.
* Choose appropriate modulation depth and response characteristics.
* Avoid overdriving visual parameters.
* Verify results during playback.

The skill must integrate with the existing scene-authoring and engine tool workflows.

⸻

8. R&D Prototypes

Before committing to production dependencies, implement focused experiments.

Prioritize experiments that resolve architectural uncertainties.

At minimum investigate:

Experiment A: Extended DSP analysis

Compare existing engine output against Essentia and relevant alternatives.

Determine which additional features provide meaningful improvements.

Experiment B: Semantic music analysis

Prototype CLAP and MOSS-Music.

Test:

* Complete tracks.
* Individual stems.
* Different time ranges.
* Repeated sections.
* Short musical events.

Compare model descriptions against actual audio and ground-truth annotations.

Experiment C: Cross-stem intelligence

Develop a prototype that compares multiple stems and identifies relationships between their activity.

Determine which relationships can be measured reliably and which require model interpretation.

Experiment D: Scene-aware creative direction

Give an agent:

* A complete song overview.
* Selected stem analyses.
* A song timeline.
* A scene art specification.

Ask it to develop an audio-visual direction plan.

Repeat using the same music and multiple contrasting scene specifications.

Evaluate whether the recommendations remain musically grounded while respecting each scene’s identity.

Experiment E: Performance and deployment

Test inference and analysis on:

* Apple Silicon.
* A representative Windows machine.
* CPU-only configurations.
* Available GPU acceleration.

Measure the impact of model size, quantization and audio duration.

Determine which operations should be available locally without GPU acceleration.

Do not assume a model that works on an M-series development machine will be suitable for the lower-end Windows deployment environment.

⸻

9. Engine Architecture and Integration Requirements

Preserve the existing AV Gen architecture.

Do not rewrite the audio subsystem.

Investigate the smallest coherent extension that supports the new capabilities.

Important requirements:

Offline processing

* Asynchronous execution.
* Cancellation support.
* Progress reporting.
* Persistent results.
* Incremental analysis where practical.
* Reanalysis when relevant source files or configurations change.
* Cache invalidation.
* Versioned analysis results.
* Graceful handling of missing models.

Real-time isolation

* No expensive model inference in the audio callback.
* No unpredictable allocations in real-time processing.
* No interference with existing live audio signals.
* No blocking of rendering or playback.
* Clear ownership boundaries between offline analysis and live DSP.

Project persistence

Investigate how to store:

* Track analysis.
* Stem analysis.
* Section information.
* Feature timelines.
* Semantic descriptions.
* Model metadata.
* Confidence values.
* Analysis versions.
* Feed configurations.

Avoid unnecessarily duplicating large audio data.

Extensibility

The architecture should allow new analysis algorithms and models to be introduced without changing the agent-facing API every time.

Consider an internal analysis-provider abstraction where appropriate.

Do not overengineer a generic plugin framework if a smaller design will suffice.

Tool design

Tools must be:

* Discoverable.
* Structured.
* Typed.
* Consistent with existing AV Gen conventions.
* Useful for autonomous agent investigation.
* Efficient in their response sizes.

Prefer focused queries over huge all-encompassing responses.

⸻

10. Development and Quality Requirements

This project must follow the established AV Gen development standards.

Test-driven development

* Write tests before implementing new functionality where practical.
* Add deterministic tests for analytical algorithms.
* Use reference audio fixtures.
* Test malformed and unsupported audio.
* Test missing stems.
* Test offsets and synchronization.
* Test cache invalidation.
* Test asynchronous processing.
* Test cancellation.
* Test serialization and project reopening.
* Test tool schemas and structured errors.
* Test that offline analysis cannot interfere with live playback.

Performance

Benchmark:

* Import-time analysis.
* Background analysis.
* Full-song processing.
* Per-stem processing.
* Model inference.
* Memory usage.
* Cache size.
* Agent query latency.

Measure performance on both Apple Silicon and Windows hardware.

Do not introduce unnecessary runtime dependencies or memory overhead.

Documentation

Update relevant:

* Architecture documentation.
* ADRs.
* Tool documentation.
* Agent skills.
* Analysis feature documentation.
* Model deployment documentation.
* Evaluation methodology.
* Benchmark reports.

Document licensing and distribution requirements for every adopted third-party dependency and model.

⸻

11. Project Execution Plan

Execute the project in the following stages.

Stage 1 — Deep research and codebase audit

Deliver:

* Existing subsystem assessment.
* Existing capability inventory.
* Architectural gaps.
* Third-party technology comparison.
* Model comparison.
* Licensing assessment.
* Performance and deployment considerations.
* Initial feature taxonomy.

Do not begin major implementation.

Stage 2 — Architecture and implementation planning

Develop:

* Proposed music-intelligence architecture.
* Analysis data model.
* Agent-facing API proposals.
* Offline processing architecture.
* Caching and persistence strategy.
* Evaluation suite architecture.
* Skill architecture.
* Dependency recommendations.
* Development milestones.
* Risks and unresolved questions.

Produce a prioritized implementation plan with concrete acceptance criteria.

Stage 3 — R&D and evaluation suite

Build the evaluation framework early.

Implement focused prototypes for promising algorithms and models.

Establish baseline results using existing AV Gen functionality.

Produce comparison reports.

Use the results to make actual technology-selection decisions.

Do not select a dependency simply because it has impressive advertised capabilities.

Stage 4 — Core engine implementation

Implement the selected architecture:

* Song overview.
* Time-indexed feature analysis.
* Extended per-stem analysis.
* Stem comparison.
* Musical event representation.
* Feed configuration.
* Semantic analysis integration where justified.
* Persistence and caching.

Maintain strict isolation from the live audio pipeline.

Stage 5 — Agent skills and creative direction

Implement:

* audio-analysis.
* audio-visual-direction.

Integrate them with existing agent workflows and scene specifications.

Validate their operation using actual engine tools.

Stage 6 — Integration and evaluation

Run the complete evaluation suite.

Test multiple genres and stem configurations.

Test the same music against multiple scene art specifications.

Identify failures and improve the analysis or skills.

Run regression tests and performance benchmarks.

Stage 7 — Production readiness

Complete:

* Documentation.
* Dependency and licensing audit.
* Cross-platform validation.
* Performance verification.
* Regression testing.
* CI integration.
* Final architectural audit.

⸻

12. Prioritization and Decision-Making

Do not treat every potential feature as equally important.

Prioritize capabilities based on their actual value to AV Gen.

My initial priorities are:

Highest priority

1. Whole-song understanding.
2. Time-indexed feature analysis.
3. Per-stem analysis.
4. Cross-stem comparisons.
5. Agent audio-analysis skill.
6. Scene-aware audio-visual creative-direction skill.
7. Evaluation suite.

Second priority
8. Better harmonic and melodic understanding.
9. Musical event detection.
10. Semantic music tagging.
11. Local music-language-model inference.
12. Advanced arrangement analysis.

Longer-term exploration
13. More sophisticated musical reasoning.
14. Advanced musical motif detection.
15. More elaborate scene-aware creative planning.

This is an initial prioritization, not a mandate to implement features regardless of research findings.

Recommend changes when evidence supports them.

⸻

13. Constraints and Non-Goals

The following constraints are mandatory.

* Do not rewrite the existing audio pipeline.
* Do not introduce expensive processing into live playback.
* Do not build stem separation; AV Gen uses bring-your-own-stems.
* Do not make cloud inference mandatory.
* Do not assume conventional song structure.
* Do not assume every track has a stable tempo.
* Do not treat AI-generated musical descriptions as ground truth.
* Do not build an agent skill that depends on nonexistent tools.
* Do not let music interpretation override the active scene’s art specification.
* Do not turn every musical characteristic into a visual effect.
* Do not introduce a large dependency without evaluating its licensing and maintenance.
* Do not sacrifice cross-platform compatibility for an unnecessarily sophisticated model.
* Do not rewrite existing systems simply to make the new architecture look cleaner.

AV Gen is an existing, substantial C++23 engine. Evolve it.

⸻

14. Definition of Success

The project is successful when an AV Gen agent can receive a new track and its available stems and perform the following workflow:

1. Investigate the complete musical identity of the track.
2. Understand its structure and major musical developments.
3. Analyze the characteristics of individual stems.
4. Compare the stems and understand their relationships.
5. Identify meaningful musical events and opportunities.
6. Investigate specific time ranges when necessary.
7. Understand the active scene’s art direction and narrative.
8. Develop a coherent audio-visual creative strategy consistent with that scene.
9. Configure appropriate audio feeds and signal sources.
10. Propose deliberate modulation and event-driven visual behavior.
11. Verify the implementation against actual playback.
12. Avoid generic, excessive or artistically inappropriate audio reactivity.

The resulting system should make AV Gen agents substantially better at creating intentional audiovisual experiences.

We are not trying to build a music player with more sophisticated meters.

We are building a music-intelligence capability that allows an audiovisual creative agent to understand what it is working with, recognize what makes the music interesting, and make better artistic decisions.

The ultimate objective is for the music to influence the scene’s creative expression without compromising the scene’s established identity.

Begin with Stage 1. Research thoroughly, inspect the actual implementation, challenge assumptions and return with an evidence-backed assessment and proposed plan before undertaking major implementation.
