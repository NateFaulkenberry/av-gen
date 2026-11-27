# ADR-2291: Studio's type, colour roles and metrics are tokens, tested without ImGui

- Status: Accepted (2026-11-27), ui/114-shell (Studio UI overhaul, Phase B M2; plan section 6, owner answer Q-N6)
- Code: `ui/kit/tokens.*`, `ui/theme.*`, `ui/kit/fonts.*`, `ui/kit/font_data.hpp`, `ui/kit/icons.hpp`,
  `ui/kit/fonts/` (faces and licences), `cmake/EmbedFonts.cmake`, `src/CMakeLists.txt`, `cmake/Install.cmake`,
  `ui/imgui_layer.cpp`

## Context

Studio drew everything in ImGui's 15 px bitmap font, rows about 31 pt apart, every surface rounded 4 to 6 pt, and 149
literal colours bypassed the theme's 20 roles. The theme's numbers could only be checked with a window.

## Decision

1. **Tokens.** Every colour value and metric lives in `ui/kit/tokens.*`, ImGui-free. `ui/theme.cpp` converts them into
   `ui::Palette` and ImGui's style. New roles: `live` (the only red fill), `draft`, `agent`, `dirty`, `held`,
   `waiting`, `focus`; `textDisabled` and `border` raised to 4.7:1 and 2.2:1 on a panel (dark).
2. **Contrast is tested** for every pair in use, in both themes: body text 7:1, secondary text and text on fills
   4.5:1, disabled text and meaningful marks 3:1, dividers 2:1.
3. **Metrics:** Inter 13 pt, JetBrains Mono 12 pt, frame padding 6 x 3, item spacing 8 x 4: a 19 pt control and a 23 pt
   row. Radii 0 on panels, 2 on frames, 3 on popups. A 1280 x 720 pt minimum window.
4. **Fonts:** Inter 4.1 (Regular, SemiBold) and JetBrains Mono 2.304 (OFL 1.1), Lucide 0.460.0 icons (ISC) merged into
   both, compiled into the binary by `cmake/EmbedFonts.cmake`, licences beside the faces and in the package's
   THIRD-PARTY.md. `style.FontSizeBase` is set before any font is added.
5. **The colour-literal lint:** a test counts literal colours per file under `src/ui`; a file not on its allowlist may
   have none, and a listed count may only go down.

## Consequences

- Every legacy panel is drawn at the new metrics (risk R7; reviewed in the M2 captures).
- The whole Lucide font is embedded (676 KB): subsetting it needs fontTools, which this machine does not have. ImGui
  1.92 rasterises only the glyphs drawn, and `ui/kit/icons.hpp` names the subset Studio uses.

## Revisit triggers

- A role added without a contrast rule; the lint allowlist reaching zero (Phase G).
