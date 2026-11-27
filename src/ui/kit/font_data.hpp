#pragma once

// Studio's interface fonts, compiled in (ADR-2291; cmake/EmbedFonts.cmake generates the definitions from
// src/ui/kit/fonts/, where each face sits beside its licence):
//   Inter 4.1 Regular and SemiBold (SIL OFL 1.1), JetBrains Mono 2.304 Regular (SIL OFL 1.1), Lucide 0.460.0 (ISC).

#include <cstddef>

namespace avgen::ui::kit {

struct EmbeddedFont {
    const unsigned char* data = nullptr;
    std::size_t size = 0;
};

[[nodiscard]] EmbeddedFont interRegular();
[[nodiscard]] EmbeddedFont interSemiBold();
[[nodiscard]] EmbeddedFont jetBrainsMono();
[[nodiscard]] EmbeddedFont lucideIcons();

} // namespace avgen::ui::kit
