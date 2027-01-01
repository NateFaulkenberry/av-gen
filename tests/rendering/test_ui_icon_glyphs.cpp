// ADR-2291: every icon Studio draws comes from the Lucide source, in every interface face. Inter carries glyphs of its
// own in the Private Use Area, and a merged ImGui font takes a codepoint from the first source that has one, so a
// text face must exclude the icon range or its letterform wins (the 2026-11-27 captures: Edit, Render, Perform and
// Undo drew Cyrillic and Latin letters). The list is the icon table itself, so a new icon is checked automatically.
//
// In this binary because it needs the interface fonts, which only avgen_platform compiles in. It builds a headless
// ImGui context and the real atlas; no window and no GPU.

#include "rendering/imgui_errors.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <imgui_internal.h>

#include <string>

using namespace avgen::ui;

namespace {
std::uint32_t decodeUtf8(std::string_view s) {
    unsigned int cp = 0;
    const int n = ImTextCharFromUtf8(&cp, s.data(), s.data() + s.size());
    REQUIRE(n == static_cast<int>(s.size())); // one codepoint per icon
    return cp;
}
} // namespace

TEST_CASE("Every icon in the table resolves to the Lucide source in every interface face", "[ui][fonts][icons]") {
    ImGuiContext* ctx = ImGui::CreateContext();
    testui::failOnImGuiErrors();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(1280, 720);
    REQUIRE(kit::loadFonts());
    REQUIRE(kit::icon::kAll.size() >= 30);

    for (const auto& [faceName, font] : {std::pair{"Inter", kit::uiFont()}, std::pair{"Inter SemiBold", kit::strongFont()},
                                         std::pair{"JetBrains Mono", kit::monoFont()}}) {
        REQUIRE(font != nullptr);
        ImFontBaked* baked = font->GetFontBaked(13.0f);
        REQUIRE(baked != nullptr);
        for (const kit::icon::IconEntry& icon : kit::icon::kAll) {
            INFO(faceName << ": " << icon.name << " (" << icon.lucide << ")");
            // The table's UTF-8 and its codepoint agree, and the codepoint is in the range the text faces exclude.
            CHECK(decodeUtf8(icon.utf8) == icon.codepoint);
            CHECK(icon.codepoint >= kit::icon::kRangeFirst);
            CHECK(icon.codepoint <= kit::icon::kRangeLast);
            const ImFontGlyph* glyph = baked->FindGlyphNoFallback(static_cast<ImWchar>(icon.codepoint));
            REQUIRE(glyph != nullptr);
            REQUIRE(static_cast<int>(glyph->SourceIdx) < font->Sources.Size);
            CHECK(std::string(font->Sources[glyph->SourceIdx]->Name) == kit::kIconSourceName);
            CHECK(glyph->Visible);
        }
        // The control: an ordinary letter still comes from the text face.
        const ImFontGlyph* letter = baked->FindGlyphNoFallback(static_cast<ImWchar>('E'));
        REQUIRE(letter != nullptr);
        CHECK(std::string(font->Sources[letter->SourceIdx]->Name) != kit::kIconSourceName);
    }
    ImGui::DestroyContext(ctx);
}
