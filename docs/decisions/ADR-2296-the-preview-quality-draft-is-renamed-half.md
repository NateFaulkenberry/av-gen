# ADR-2296: the output preview's "Draft" quality is renamed "Half", with no alias

- Status: Accepted (2026-11-27), ui/114-shell (Studio UI overhaul, Phase B M2; orchestrator decision O9)
- Code: `ui/output_preview.*` (`PreviewQuality::Half`, name `"half"`, label "Half"), `ui/control_panel.cpp`,
  `app/settings.cpp`

## Context

The overhaul adds a Draft *view* (E47: per-feature treatments of the scene). The output preview already had a
quality rung called "Draft" that only halves the pixel count. Two different things under one word would mislead.

## Decision

The rung is `PreviewQuality::Half`, saved as `"half"` and labelled "Half". There is no alias: a settings file that
still says `"draft"` is refused by the settings parser with its usual message (`must be half, realtime or native`),
as any unknown value is.

## Consequences

- A person who saved "draft" sees the settings refusal once and picks a quality again. The owner's settings do not
  use it (checked: `native`).

## Revisit triggers

- None expected.
