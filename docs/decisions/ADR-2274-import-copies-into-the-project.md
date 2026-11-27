# ADR-2274: Import copies into the project, and external assets are the engine's word

- Status: Accepted (2026-11-27), ui/114-project (Studio UI overhaul, Phase B, specialist A1; plan `114-studio-ui-overhaul/03-phase-a/PHASE-A-PLAN.md`)
- Code: `ui/studio/project_assets.*`

## Context

Owner direction (2026-11-27): projects carry their own assets. Import copies into the project by default; anything
referenced from outside is "external", with an offer to bundle it. The engine side is programme 115's asset-root
contract, not built yet. Today one "Open" verb also adds files to the project.

## Decision

1. Import is separate from open. Models, environments and textures go through `asset.import`, the music through
   `asset.import_audio`, stems through `audio.import_stem` (a key from the file name); all copy into the project on
   main. A project file is refused with "open it instead"; an unsupported file is refused before any call (WebP, M4A
   and OGG are not offered, plan Q10). When the project has music, an audio file asks: as a stem (the default) or
   replace the music.
2. Reference mode is refused with "not in this build" until the engine offers it.
3. `scopeOf` reads an asset record's `scope`; a record without one is Unknown, never classified from its path.
   `bundleGate` reads session.info's tool detail for `project.localize_assets`: "Bundling into the project is not in
   this build" until it is supported.

## Consequences

- The UI code binds to the asset-root contract without change when it lands.

## Revisit triggers

- The asset-root contract lands (`mode`, `scope`, `project.localize_assets`).
