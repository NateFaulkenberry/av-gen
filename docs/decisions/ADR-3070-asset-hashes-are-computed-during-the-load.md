# ADR-3070: a project's audio files are hashed while the rest of it loads

Status: accepted (2026-12-19), eng/project-loading-s1

Builds on ADR-1981 (an asset's hash is kept by path, size and modification time), ADR-440 (the saved baseline the dirty
check compares with).

## Context

The end of a load builds the saved baseline (`markProjectSaved`), which writes every asset reference with its size and
SHA-256. The first build after an open hashed the song and every stem there, one after another: 0.83 s of the main thread
for Neon Dreams' song and nine stems (Phase 1 `sample`, `sha256File` under `keptFileRef`).

## Decision

When the project's audio and stems are known (before the scene is built), `Engine::warmAssetHashes` hashes those files on
worker threads into the ADR-1981 cache. `markProjectSaved` waits for them (`awaitAssetHashes`) before it builds the
document, so the baseline is the one a serial hash would have built.

## Consequences

The hashing overlaps the scene build instead of following it.
