# ADR-2276: Where new projects go, and manual-only mode, are settings

- Status: Accepted (2026-11-27), ui/114-project (Studio UI overhaul, Phase B, specialist A1; plan `114-studio-ui-overhaul/03-phase-a/PHASE-A-PLAN.md`)
- Code: `app/settings.*` (`AppSettings::studio`)

## Context

Plan Q-N3: new projects go in a visible "AV Gen" folder in Documents, changeable in Settings. J3: agents can be
switched off (manual-only mode). Both belong to the person and the machine, never to a project.

## Decision

`AppSettings::studio` holds `projectsLocation` ("" means `~/Documents/AV Gen`) and `manualOnly` (Create leaves the
workspace bar; a new project lands in Edit). A settings file without the section, or with a wrong type, keeps the
defaults.

## Consequences

- Until the operator session can write to a folder the person picked (U-2, with the asset-root contract), only the
  default location is writable; any other shows the engine's refusal with its recovery.

## Revisit triggers

- U-2 lands.
