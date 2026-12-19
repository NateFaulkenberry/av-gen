# ADR-3071: a project's audio analysis is kept on disk between opens

Status: accepted (2026-12-19), eng/project-loading-s2

Builds on ADR-1811 (per-user caches in `~/Library/Caches/avgen`), ADR-2221 (the navmesh cache's precedent), ADR-1020
(timbre), ADR-1520 (stems), ADR-3069 (timbre on workers).

## Context

After step 1 (ADR-3065..3070) the largest part of Neon Dreams' open was its audio: the song's analysis (the analyzer,
the offline beat grid, the meter, the causal onsets), the song's timbre and nine stem analyses. That came to about
1.2 s of the "Loading audio" stage, and every open computed the same answer for the same files again.

## Decision

`analysis::AnalysisCache` stores each result under a key made of everything it depends on:

- **The audio.** A 128-bit content hash (`fastHash128`, several GB/s): the decoded song's samples, rate and channel
  count (so an arrangement of clips keys on its mixdown), or a stem file's bytes.
- **The parameters.** Every field of `AnalyzerConfig` (bands included), `BeatTrackerConfig`, the stem configuration
  (onset settings, tier, trim) and `TimbreConfig`. Each config's size is asserted, so a new field stops the build until
  it is keyed.
- **The analyzer.** `kAnalysisCacheVersion`, the records' sizes, and the analyzers' fingerprint: the hash of the mix,
  stem and timbre analyzers' output on a fixed four-second probe signal, computed once per process. A change to an
  analyzer's arithmetic that shows in that output invalidates every entry without a version bump.

A hit is the bytes a fresh analysis produced, read back. The tests compare every field of every frame, the spectra, the
beat grid, the meter, the stems' frames and their file facts. A missing, truncated, other-version, other-key or
bad-checksum entry is a miss, and the analysis runs as it always did.

**No padding is ever written.** A padding byte holds whatever that memory held before, so a struct written whole makes
the key, the fingerprint or the payload differ from one process to the next. The first build did this: the probe's
frames carried stack garbage in their padding, so every key changed with each launch, and a reopen in a new process
never hit. The in-process tests could not see it, because the fingerprint is computed once per process.
`ByteWriter::pod` and `vec` now accept only arithmetic types, enums, arrays of those, and the configs that opt in with
their size pinned to the sum of their fields. The padded records (`StemFrame`, `CausalOnsets`, `MeterEstimate`,
`TimbreFeatures`) are written field by field. A padded type passed whole fails to compile.

**Where.** `~/Library/Caches/avgen/analysis`: the per-user cache directory, not the project folder or the project file,
because the analysis belongs to the machine, not the work, and the project stays self-contained and small. Entries are
written atomically (a temporary file, then a rename), and the folder is held under `AVGEN_ANALYSIS_CACHE_MB` (default
2048 MB) with the least recently used entries deleted first. `AVGEN_ANALYSIS_CACHE=<dir>` moves it and `off` turns it
off. Each test process gets its own empty cache under its temporary directory.

## Consequences

The second and later opens of a project read its analysis instead of running it. The first open pays the analysis as
before, plus the write: about 50 MB for Neon Dreams' song, whose frames carry two 1,025-bin spectra each, and a few MB a
stem.
