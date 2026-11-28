#pragma once

// Studio's type (ADR-2291): Inter for the interface, JetBrains Mono for values, times, hashes and the playhead, and
// the Lucide icons merged into both, so an icon sits on any line of text. All compiled in (font_data.hpp).
//
// `loadFonts` runs once, after the style's `FontSizeBase` is set (applyTheme) and before the first frame. Sizes are in
// points; ImGui 1.92 rasterises at the framebuffer scale itself.

struct ImFont;

namespace avgen::ui::kit {

// The name each face's source is given in the atlas ("Lucide" for the icons): the atlas test reads it back.
inline constexpr const char* kIconSourceName = "Lucide";

// Adds the faces to the current ImGui context's atlas. The first is the default font. False if a face failed to load,
// in which case ImGui's own font is the default and the others fall back to it.
bool loadFonts();

[[nodiscard]] ImFont* uiFont();      // Inter Regular (the default)
[[nodiscard]] ImFont* strongFont();  // Inter SemiBold: headings, the project name
[[nodiscard]] ImFont* monoFont();    // JetBrains Mono

// RAII: draw in the mono face at its size (12 pt) / the strong face at the UI size.
class MonoScope {
public:
    MonoScope();
    ~MonoScope();
    MonoScope(const MonoScope&) = delete;
    MonoScope& operator=(const MonoScope&) = delete;
};
class StrongScope {
public:
    StrongScope();
    ~StrongScope();
    StrongScope(const StrongScope&) = delete;
    StrongScope& operator=(const StrongScope&) = delete;
};

} // namespace avgen::ui::kit
