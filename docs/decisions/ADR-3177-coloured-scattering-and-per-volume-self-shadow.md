# ADR-3177: The march scatters in colour, and a placed volume shades itself on its own terms

Status: accepted

## Context

The march (ADR-562) scattered the scene's light with ONE scalar weight per sample: `(fogDensity + sum of each medium's
density x its scatter weight) x scattering`, multiplied by the in-scattered light. A medium could tint what it glowed
(emission) but not what it scattered, so a green smoke lit by a white key was white. Self-shadow (ADR-570) is one
environment setting (`volumeShadowSteps`, `volumeShadowStrength`) for every medium together, off by default.

## Decision

- **The scattering is a colour.** `mediumScatter` is a `vec3`: each medium adds `density x weight x mediumAlbedo(s)`, and
  `mediumAlbedo` is exactly 1 for the fog bank, vortex and tornado and the volume's `color` for a volume. The fog's own
  term is `vec3(fogDensity)`. A multiplication by 1.0 is exact, so every scene without a volume renders the same bytes
  (the fog parity and self-shadow GPU suites pass unchanged).
- **A volume's self-shadow is its own.** `mediumSelfShadow` marches the same secondary ray but keeps a second optical
  depth for volumes, weighted by each volume's `selfShadow` and taking a step count the renderer sets when any volume asks
  for it (`mediaInfo.y`, 8 steps), independent of the environment's two controls; the other media keep the environment's
  exactly. The result is `exp(-tau x absorption x strength) x exp(-tauVolume x absorption)`: with no volume the second
  factor is exp(-0) = 1, exact. Off by default (`selfShadow` 0) because it costs samples where the volume is.

## Consequences

- Extinction stays grey: a coloured smoke scatters its colour and hides what is behind it without tinting it. Coloured
  extinction would need a transmittance per channel through the whole march.
- Self-shadow cost is `lights x volume steps` extra field samples per march sample inside a volume (measured below).
