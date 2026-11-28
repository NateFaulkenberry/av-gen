#include "ui/kit/fonts.hpp"

#include "core/log.hpp"
#include "ui/kit/font_data.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/tokens.hpp"

#include <imgui.h>

#include <cstdio>

namespace avgen::ui::kit {

namespace {
ImFont* g_ui = nullptr;
ImFont* g_strong = nullptr;
ImFont* g_mono = nullptr;

// The icon range, excluded from every text face. Inter carries glyphs of its own in the Private Use Area (alternate
// letterforms), and a merged font takes each codepoint from the FIRST source that has it, so without this Inter's
// glyph won at a third of the icons' codepoints and "Edit" showed a Cyrillic letter. Static: ImGui keeps the pointer.
const ImWchar kIconRange[] = {static_cast<ImWchar>(icon::kRangeFirst), static_cast<ImWchar>(icon::kRangeLast), 0};

ImFont* addFace(EmbeddedFont face, float size, const char* name, bool merge = false) {
    ImFontConfig cfg;
    cfg.FontDataOwnedByAtlas = false; // the bytes are static data in the binary
    cfg.MergeMode = merge;
    if (!merge) {
        cfg.GlyphExcludeRanges = kIconRange; // the icons come from Lucide, never from a text face
    }
    std::snprintf(cfg.Name, sizeof(cfg.Name), "%s", name);
    if (merge) {
        // Icons sit on the text's baseline and are as wide as they are tall, so a column of them lines up.
        cfg.GlyphOffset = ImVec2(0.0f, 1.0f);
        cfg.GlyphMinAdvanceX = size;
    }
    // ImGui only reads the bytes; the cast is its API's, not a write.
    return ImGui::GetIO().Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(face.data),
                                                      static_cast<int>(face.size), size, &cfg);
}

ImFont* withIcons(EmbeddedFont face, float size, const char* name) {
    ImFont* font = addFace(face, size, name);
    if (font != nullptr) {
        (void)addFace(lucideIcons(), size, kIconSourceName, true);
    }
    return font;
}
} // namespace

bool loadFonts() {
    const Metrics& m = metrics();
    g_ui = withIcons(interRegular(), m.fontUi, "Inter");
    g_strong = withIcons(interSemiBold(), m.fontUi, "Inter SemiBold");
    g_mono = withIcons(jetBrainsMono(), m.fontMono, "JetBrains Mono");
    const bool ok = g_ui != nullptr && g_strong != nullptr && g_mono != nullptr;
    if (!ok) {
        log::warn("ui: an interface font failed to load; falling back to ImGui's own");
        if (g_ui == nullptr) {
            g_ui = ImGui::GetIO().Fonts->AddFontDefault();
        }
    }
    ImGui::GetIO().FontDefault = g_ui;
    return ok;
}

ImFont* uiFont() { return g_ui; }
ImFont* strongFont() { return g_strong != nullptr ? g_strong : g_ui; }
ImFont* monoFont() { return g_mono != nullptr ? g_mono : g_ui; }

MonoScope::MonoScope() { ImGui::PushFont(monoFont(), metrics().fontMono); }
MonoScope::~MonoScope() { ImGui::PopFont(); }
StrongScope::StrongScope() { ImGui::PushFont(strongFont(), 0.0f); }
StrongScope::~StrongScope() { ImGui::PopFont(); }

} // namespace avgen::ui::kit
