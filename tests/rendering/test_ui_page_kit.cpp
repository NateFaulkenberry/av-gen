// The parts every page is made of (ui/kit/page.hpp) and the pop-ups' look, with REAL ImGui mouse and keyboard input. No
// window, no GPU. `[.page-kit-look]` (hidden) draws them into pictures: AVGEN_LOOK_DIR=<folder>.

#include "rendering/imgui_errors.hpp"
#include "rendering/ui_picture.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/theme.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cfloat>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

using namespace avgen;
using namespace avgen::ui;
using Catch::Matchers::WithinAbs;

namespace {

struct Page {
    ImGuiContext* ctx = ImGui::CreateContext();
    std::function<void()> body;
    testui::Picture look;

    explicit Page(ImVec2 size = ImVec2(900.0f, 700.0f)) {
        testui::failOnImGuiErrors();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = size;
        io.IniFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        applyTheme(app::AppearanceTheme::Dark);
        REQUIRE(kit::loadFonts());
    }
    ~Page() {
        look.close();
        ImGui::DestroyContext(ctx);
    }
    Page(const Page&) = delete;
    Page& operator=(const Page&) = delete;

    void frame() {
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        look.newFrame();
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
        ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        ImGui::Begin("page", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus);
        ImGui::PopStyleVar();
        body();
        ImGui::End();
        ImGui::Render();
        if (look.isOpen()) {
            look.draw();
            return;
        }
        for (ImTextureData* t : ImGui::GetPlatformIO().Textures) {
            if (t->Status == ImTextureStatus_WantCreate || t->Status == ImTextureStatus_WantUpdates) {
                t->SetTexID(static_cast<ImTextureID>(1));
                t->SetStatus(ImTextureStatus_OK);
            } else if (t->Status == ImTextureStatus_WantDestroy) {
                t->SetTexID(ImTextureID_Invalid);
                t->SetStatus(ImTextureStatus_Destroyed);
            }
        }
    }
    void frames(int n) {
        for (int i = 0; i < n; ++i) {
            frame();
        }
    }
    void move(ImVec2 at) {
        ImGui::GetIO().AddMousePosEvent(at.x, at.y);
        frames(2);
    }
    void mouse(bool down) {
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, down);
        frames(2);
    }
    void click(ImVec2 at) {
        move(at);
        mouse(true);
        mouse(false);
    }
    void key(ImGuiKey k) {
        ImGui::GetIO().AddKeyEvent(k, true);
        frames(2);
        ImGui::GetIO().AddKeyEvent(k, false);
        frames(2);
    }
};

// The last item's box and its middle.
struct Box {
    ImVec2 min, max;
    void take() {
        min = ImGui::GetItemRectMin();
        max = ImGui::GetItemRectMax();
    }
    [[nodiscard]] ImVec2 mid() const { return {(min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f}; }
    [[nodiscard]] float width() const { return max.x - min.x; }
    [[nodiscard]] float height() const { return max.y - min.y; }
};

// The box of the ink drawn on `dl` since vertex `from`: read from the font's own pixels, as a glyph's box says nothing of
// where its ink is. Only glyphs count (a filled shape's corners share one texel).
Box drawnInk(const ImDrawList* dl, int from) {
    const ImTextureData* tex = ImGui::GetIO().Fonts->TexData;
    Box ink{ImVec2(1e9f, 1e9f), ImVec2(-1e9f, -1e9f)};
    for (int i = 0; i + 5 < dl->IdxBuffer.Size; i += 3) { // a glyph's first triangle: its corners 0, 1 and 2
        const int v = dl->IdxBuffer[i];
        if (v < from || dl->IdxBuffer[i + 1] != v + 1 || dl->IdxBuffer[i + 2] != v + 2) {
            continue;
        }
        const ImDrawVert& a = dl->VtxBuffer[v];
        const ImDrawVert& b = dl->VtxBuffer[v + 2];
        const int x0 = static_cast<int>(std::lround(a.uv.x * static_cast<float>(tex->Width)));
        const int x1 = static_cast<int>(std::lround(b.uv.x * static_cast<float>(tex->Width)));
        const int y0 = static_cast<int>(std::lround(a.uv.y * static_cast<float>(tex->Height)));
        const int y1 = static_cast<int>(std::lround(b.uv.y * static_cast<float>(tex->Height)));
        if (x1 - x0 < 3 || y1 - y0 < 3) {
            continue;
        }
        const float sx = (b.pos.x - a.pos.x) / static_cast<float>(x1 - x0);
        const float sy = (b.pos.y - a.pos.y) / static_cast<float>(y1 - y0);
        for (int y = y0; y < y1; ++y) {
            for (int x = x0; x < x1; ++x) {
                const unsigned char* pixel = tex->Pixels + (x + y * tex->Width) * tex->BytesPerPixel;
                if (pixel[tex->BytesPerPixel - 1] > 60) { // its alpha
                    ink.min.x = std::min(ink.min.x, a.pos.x + static_cast<float>(x - x0) * sx);
                    ink.max.x = std::max(ink.max.x, a.pos.x + static_cast<float>(x - x0 + 1) * sx);
                    ink.min.y = std::min(ink.min.y, a.pos.y + static_cast<float>(y - y0) * sy);
                    ink.max.y = std::max(ink.max.y, a.pos.y + static_cast<float>(y - y0 + 1) * sy);
                }
            }
        }
    }
    return ink;
}
float drawnMiddle(const ImDrawList* dl, int from) { return drawnInk(dl, from).mid().y; }

} // namespace

TEST_CASE("Page parts: a mark and the words beside it share one middle line", "[ui][kit][page]") {
    Page page;
    float words = 0.0f;
    float marks[5] = {};
    page.body = [&] {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        int from = dl->VtxBuffer.Size;
        kit::textAt(dl, 40.0f, 100.0f, "H", palette().text);
        words = drawnMiddle(dl, from);
        int i = 0;
        for (const char* glyph : {kit::icon::kPerform, kit::icon::kSearch, kit::icon::kBell, kit::icon::kChevronDown, kit::icon::kUp}) {
            from = dl->VtxBuffer.Size;
            kit::markAt(dl, ImVec2(20.0f, 100.0f), glyph, palette().text, 15.0f);
            marks[i++] = drawnMiddle(dl, from);
        }
    };
    page.frames(3);
    CHECK_THAT(words, WithinAbs(100.0, 0.76));
    for (const float m : marks) {
        CHECK_THAT(m, WithinAbs(words, 0.76));
    }
}

// The owner chose the drawings' text (body 13 px, numbers 12 px, titles 16 px). A drawing counts the em and ImGui the whole
// height of a face, so the letters themselves are measured: a capital is 0.727 em high in Inter and 0.73 in JetBrains Mono.
TEST_CASE("Page parts: letters are as large as in the approved drawings", "[ui][kit][page]") {
    Page page;
    float body = 0.0f;
    float strong = 0.0f;
    float mono = 0.0f;
    float title = 0.0f;
    float caption = 0.0f;
    const auto capital = [](ImFont* font, float size) {
        ImGui::PushFont(font, size);
        ImFontBaked* baked = ImGui::GetFontBaked();
        const ImFontGlyph* g = baked->FindGlyph('H');
        const float high = g == nullptr ? 0.0f : (g->Y1 - g->Y0) * ImGui::GetFontSize() / baked->Size;
        ImGui::PopFont();
        return high;
    };
    page.body = [&] {
        const kit::Metrics& m = kit::metrics();
        body = capital(kit::uiFont(), 0.0f); // what every control and line of text takes without asking
        strong = capital(kit::strongFont(), m.fontHeading);
        mono = capital(kit::monoFont(), m.fontMono);
        title = capital(kit::strongFont(), m.fontTitle);
        caption = capital(kit::uiFont(), m.fontCaption);
    };
    page.frames(2);
    // A whole pixel more or less: the face is drawn at whole sizes.
    CHECK_THAT(body, WithinAbs(0.727 * 13.0, 1.0));
    CHECK_THAT(strong, WithinAbs(0.727 * 13.0, 1.0));
    CHECK_THAT(mono, WithinAbs(0.73 * 12.0, 1.0));
    CHECK_THAT(title, WithinAbs(0.727 * 16.0, 1.0));
    CHECK_THAT(caption, WithinAbs(0.727 * 12.0, 1.0));
    CHECK(body > 8.9f); // it was 7.8
}

TEST_CASE("Page parts: a list to choose from is wide enough for each of its choices", "[ui][kit][page]") {
    Page page;
    const char* const items[] = {"Off", "Frames", "Beats", "Markers"};
    std::vector<std::string> shown;
    page.body = [&] {
        shown.clear();
        for (const char* words : items) {
            ImGui::SetNextItemWidth(kit::comboWidth(items));
            if (kit::beginCombo(words, words)) {
                ImGui::EndCombo();
            }
            shown.push_back(kit::ellipsize(words, kit::comboWidth(items) - ImGui::GetStyle().FramePadding.x - 24.0f,
                                           [](std::string_view t) { return ImGui::CalcTextSize(t.data(), t.data() + t.size()).x; }));
        }
    };
    page.frames(2);
    CHECK(shown == std::vector<std::string>(std::begin(items), std::end(items)));
}

TEST_CASE("Page parts: a row of buttons that wraps starts where the row did", "[ui][kit][page]") {
    Page page(ImVec2(360.0f, 400.0f));
    ImVec2 first;
    ImVec2 second;
    ImVec2 under;
    ImVec2 field;
    page.body = [&] {
        (void)kit::fieldRow("Name");
        field = ImGui::GetCursorScreenPos();
        ImGui::Button("One choice, rather wide");
        kit::flow(200.0f);
        ImGui::Button("Under it", ImVec2(200.0f, 0.0f));
        under = ImGui::GetItemRectMin();
        ImGui::Button("The first of a row", ImVec2(200.0f, 0.0f));
        first = ImGui::GetItemRectMin();
        kit::flow(200.0f);
        ImGui::Button("The second", ImVec2(200.0f, 0.0f));
        second = ImGui::GetItemRectMin();
    };
    page.frames(2);
    CHECK(under.x == field.x); // what goes with a field stays under it
    CHECK(second.y > first.y);
    CHECK(second.x == first.x); // it was pushed in to the fields' column
}

TEST_CASE("Page parts: an icon's strokes are in the middle of its button", "[ui][kit][page]") {
    // Icons whose drawing has its middle in the middle of the square it was made in.
    const char* const glyphs[] = {kit::icon::kClose, kit::icon::kPerform, kit::icon::kInfo, kit::icon::kGpu, kit::icon::kStop, kit::icon::kDot};
    for (const float scale : {1.0f, 2.0f}) {
        Page page;
        ImGui::GetIO().DisplayFramebufferScale = ImVec2(scale, scale);
        std::vector<std::pair<std::string, ImVec2>> off;
        page.body = [&] {
            off.clear();
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const auto measure = [&](const std::string& what, const auto& draw) {
                const int from = dl->VtxBuffer.Size;
                draw();
                Box box;
                box.take();
                ImGui::SameLine();
                const ImVec2 ink = drawnInk(dl, from).mid();
                off.emplace_back(what, ImVec2(ink.x - box.mid().x, ink.y - box.mid().y));
            };
            for (std::size_t i = 0; i < std::size(glyphs); ++i) {
                ImGui::SetCursorPos(ImVec2(20.0f, 20.0f + 60.0f * static_cast<float>(i)));
                ImGui::PushID(static_cast<int>(i));
                measure("icon button " + std::to_string(i), [&] { kit::iconButton("##b", glyphs[i], "Close", session::Gate::ok()); });
                measure("small icon button " + std::to_string(i), [&] { kit::iconButton("##s", glyphs[i], "Close", session::Gate::ok(), 0, ImVec2(22.0f, 22.0f)); });
                for (const kit::ButtonSize size : {kit::ButtonSize::Row, kit::ButtonSize::Page, kit::ButtonSize::Bar, kit::ButtonSize::Foot}) {
                    ImGui::PushID(static_cast<int>(size));
                    measure("button " + std::to_string(i) + " size " + std::to_string(static_cast<int>(size)),
                            [&] { kit::button("##w", {.size = size, .icon = glyphs[i], .wordless = true}); });
                    ImGui::PopID();
                }
                ImGui::PopID();
            }
        };
        page.frames(3);
        REQUIRE(off.size() == std::size(glyphs) * 6);
        for (const auto& [what, by] : off) {
            INFO(what << " at " << scale << "x: " << by.x << ", " << by.y);
            CHECK(std::abs(by.x) <= 0.51f / scale);
            CHECK(std::abs(by.y) <= 0.51f / scale);
        }
    }
}

TEST_CASE("Page parts: a button is pressed by a click, and not while it can't be", "[ui][kit][page][real-input]") {
    Page page;
    Box go;
    Box no;
    int pressed = 0;
    int refused = 0;
    page.body = [&] {
        ImGui::SetCursorPos(ImVec2(20.0f, 20.0f));
        pressed += kit::button("Render", {.kind = kit::ButtonKind::Primary, .size = kit::ButtonSize::Page, .icon = kit::icon::kRender}) ? 1 : 0;
        go.take();
        ImGui::SetCursorPos(ImVec2(20.0f, 80.0f));
        refused += kit::button("Save", {.kind = kit::ButtonKind::Danger}, session::Gate{session::GateState::Disabled, "No project", {}}) ? 1 : 0;
        no.take();
    };
    page.frames(2);
    CHECK(go.height() == kit::metrics().pageButton);
    CHECK(no.height() == kit::metrics().fieldHeight);
    page.click(go.mid());
    page.click(no.mid());
    CHECK(pressed == 1);
    CHECK(refused == 0);
}

TEST_CASE("Page parts: a card folds on its heading and keeps what is in it inside", "[ui][kit][page][real-input]") {
    Page page;
    Box field;
    Box after;
    bool open = false;
    page.body = [&] {
        ImGui::SetCursorPos(ImVec2(20.0f, 20.0f));
        ImGui::BeginChild("column", ImVec2(400.0f, 600.0f));
        open = kit::beginCard({.id = "Stage", .title = "Stage", .state = {.text = "Studio Display", .dot = 1}});
        if (open) {
            (void)kit::fieldRow("Display");
            static char text[8] = "x";
            ImGui::InputText("##display", text, sizeof(text));
            field.take();
        }
        kit::endCard();
        ImGui::Dummy(ImVec2(10.0f, 10.0f));
        after.take();
        ImGui::EndChild();
    };
    page.frames(3);
    REQUIRE(open);
    CHECK(field.height() == kit::metrics().fieldHeight);
    CHECK_THAT(field.max.x, WithinAbs(420.0 - kit::metrics().cardPad, 0.5)); // the card's padding, not its edge
    const float tall = after.min.y;
    page.click(ImVec2(100.0f, 38.0f));
    CHECK_FALSE(open);
    CHECK(after.min.y < tall);
    CHECK_THAT(after.min.y, WithinAbs(20.0 + kit::metrics().cardHead + kit::metrics().cardGap, 0.5));
    page.click(ImVec2(100.0f, 38.0f));
    CHECK(open);
    CHECK(after.min.y == tall);
}

TEST_CASE("Page parts: what is in a locked card can't be changed", "[ui][kit][page][real-input]") {
    Page page;
    Box box;
    bool on = false;
    page.body = [&] {
        if (kit::beginCard({.id = "Look", .title = "Look", .locked = true})) {
            (void)kit::check("Smoke", &on);
            box.take();
        }
        kit::endCard();
    };
    page.frames(2);
    page.click(box.mid());
    CHECK_FALSE(on);
}

TEST_CASE("Page parts: in a locked card only the controls are faint", "[ui][kit][page][real-input]") {
    Page page;
    bool locked = false;
    bool open = false;
    float gain = 0.5f;
    std::vector<unsigned> strengths; // the alpha of what was drawn since the last look, without what was there before
    ImVec2 part;
    page.body = [&] {
        strengths.clear();
        const auto strongest = [&](int from) {
            const ImDrawList* dl = ImGui::GetWindowDrawList();
            unsigned most = 0;
            for (int i = from; i < dl->VtxBuffer.Size; ++i) {
                most = std::max(most, (dl->VtxBuffer[i].col >> IM_COL32_A_SHIFT) & 0xFFU);
            }
            strengths.push_back(most);
        };
        const auto drawn = [&](const auto& draw) {
            const int from = ImGui::GetWindowDrawList()->VtxBuffer.Size;
            draw();
            strongest(from);
        };
        if (kit::beginCard({.id = "Sound in", .title = "Sound in", .locked = locked})) {
            drawn([] { kit::textRow("Signal", "48 kHz"); });
            drawn([] {
                kit::fieldRow("Level");
                kit::meter(0.5f, "-18 dBFS");
            });
            drawn([] { kit::cardNote(kit::Tone::Warning, "It is disconnected."); });
            drawn([] { kit::listRow("song", {.name = "Slow One", .number = 3, .detail = "File not found", .detailTone = kit::Tone::Warning}); });
            kit::fieldRow("Gain");
            drawn([&] { kit::slider("##gain", &gain, 0.0f, 1.0f, "%.2f"); });
            drawn([&] { kit::button("Add"); });
            part = ImGui::GetCursorScreenPos();
            open = kit::cardPart("more", "Separate channels", {}, false);
            if (open) {
                drawn([&] { kit::button("Use"); });
            }
        }
        kit::endCard();
        kit::textRow("After", "the card");
        CHECK(ImGui::GetStyle().Alpha == 1.0f);
    };
    page.frames(3);
    REQUIRE(strengths.size() == 6);
    for (const unsigned s : strengths) {
        CHECK(s == 255U);
    }
    locked = true;
    page.frames(3);
    REQUIRE(strengths.size() == 6);
    for (std::size_t i = 0; i < 4; ++i) { // the words, the meter, the note and the name in the list
        INFO("reading " << i);
        CHECK(strengths[i] == 255U);
    }
    CHECK(strengths[4] < 200U);
    CHECK(strengths[5] < 200U);
    // A part of it still opens, and what is in that is locked too.
    page.click(ImVec2(part.x + 40.0f, part.y + 16.0f));
    REQUIRE(open);
    REQUIRE(strengths.size() == 7);
    CHECK(strengths[6] < 200U);
}

TEST_CASE("Page parts: a slider is dragged, its number is typed, and one edit ends once", "[ui][kit][page][real-input]") {
    Page page;
    Box whole;
    float value = 0.0f;
    int ends = 0;
    page.body = [&] {
        ImGui::SetCursorPos(ImVec2(20.0f, 20.0f));
        ImGui::SetNextItemWidth(400.0f);
        (void)kit::slider("##level", &value, 0.0f, 10.0f, "%.1f");
        whole.take();
        ends += ImGui::IsItemDeactivatedAfterEdit() ? 1 : 0;
    };
    page.frames(2);
    CHECK(whole.width() == 400.0f);
    const float track = 400.0f - kit::metrics().numberField - 8.0f;
    page.move(ImVec2(20.0f + track * 0.5f, whole.mid().y));
    page.mouse(true);
    CHECK_THAT(value, WithinAbs(5.0, 0.3));
    page.move(ImVec2(20.0f + track + 60.0f, whole.mid().y)); // past its end
    CHECK(value == 10.0f);
    CHECK(ends == 0);
    page.mouse(false);
    CHECK(ends == 1);
    // The number: a double click, then the keys.
    const ImVec2 number(whole.max.x - 20.0f, whole.mid().y);
    page.move(number);
    for (int i = 0; i < 2; ++i) {
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        page.frame();
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        page.frame();
    }
    ImGui::GetIO().AddInputCharactersUTF8("2.5");
    page.frames(2);
    page.key(ImGuiKey_Enter);
    CHECK_THAT(value, WithinAbs(2.5, 1e-4));
    CHECK(ends == 2);
}

TEST_CASE("Page parts: a box is ticked and a list is opened by a click", "[ui][kit][page][real-input]") {
    Page page;
    Box tick;
    Box list;
    bool on = false;
    bool open = false;
    page.body = [&] {
        ImGui::SetCursorPos(ImVec2(20.0f, 20.0f));
        (void)kit::check("Play from the start", &on);
        tick.take();
        ImGui::SetCursorPos(ImVec2(20.0f, 60.0f));
        ImGui::SetNextItemWidth(200.0f);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        open = kit::beginCombo("##display", "A very long name of a display that does not fit in the field");
        if (open) {
            ImGui::EndCombo();
        }
        list = Box{at, ImVec2(at.x + 200.0f, at.y + ImGui::GetFrameHeight())};
    };
    page.frames(2);
    page.click(ImVec2(tick.max.x - 4.0f, tick.mid().y)); // on its words
    CHECK(on);
    page.click(ImVec2(list.max.x - 8.0f, list.mid().y)); // on its chevron
    CHECK(open);
}

TEST_CASE("Page parts: a list row and the buttons at its end are pressed apart", "[ui][kit][page][real-input]") {
    Page page;
    int last = -1;
    Box row;
    page.body = [&] {
        ImGui::SetCursorPos(ImVec2(20.0f, 20.0f));
        ImGui::BeginChild("list", ImVec2(300.0f, 200.0f));
        const kit::RowMark marks[] = {{"##up", kit::icon::kUp, "Move up", session::Gate{session::GateState::Disabled, "It is the first", {}}},
                                      {"##remove", kit::icon::kClose, "Remove"}};
        const int did = kit::listRow("one", {.name = "Night Harbor", .number = 1, .detail = "3:42", .first = true}, marks);
        row.take();
        last = did != -1 ? did : last;
        ImGui::EndChild();
    };
    page.frames(2);
    const float y = 20.0f + kit::metrics().listRow * 0.5f;
    page.click(ImVec2(60.0f, y));
    CHECK(last == kit::kRowPressed);
    page.click(ImVec2(308.0f, y));
    CHECK(last == 1);
    last = -1;
    page.click(ImVec2(282.0f, y)); // can't go up
    CHECK(last == -1);
}

TEST_CASE("Page parts: the page bar keeps its buttons at the right, and under the title when it is narrow", "[ui][kit][page][real-input]") {
    for (const float width : {900.0f, 300.0f}) {
        Page page(ImVec2(width, 500.0f));
        int pressed = -1;
        float bottom = 0.0f;
        page.body = [&] {
            const kit::PageAction actions[] = {{.label = "Open"}, {.label = "Start projection", .kind = kit::ButtonKind::Primary}};
            const int did = kit::pageBar("##bar", "Show setup", "Studio Display, 60 Hz, one song", actions);
            pressed = did >= 0 ? did : pressed;
            bottom = ImGui::GetCursorScreenPos().y;
        };
        page.frames(2);
        const float one = 2.0f * kit::metrics().pageBarPad + kit::metrics().pageButton + 1.0f;
        CHECK(bottom == (width > 500.0f ? one : one + kit::metrics().pageButton + kit::metrics().gapGroup));
        page.click(ImVec2(width - kit::metrics().pageMargin - 10.0f, bottom - 20.0f));
        CHECK(pressed == 1);
    }
}

TEST_CASE("Page parts: the page bar's buttons take another line when one is not enough", "[ui][kit][page]") {
    Page page(ImVec2(320.0f, 500.0f));
    const kit::PageAction actions[] = {{.label = "Show a test card"}, {.label = "Not now"}, {.label = "Start projection", .kind = kit::ButtonKind::Primary}};
    float bottom = 0.0f;
    page.body = [&] {
        (void)kit::pageBar("bar", "Show setup", "", actions);
        bottom = ImGui::GetCursorScreenPos().y;
    };
    page.frames(3);
    const float two = bottom;
    ImGui::GetIO().DisplaySize = ImVec2(900.0f, 500.0f);
    page.frames(3);
    const float one = bottom;
    CHECK(two > one + 2.0f * kit::metrics().pageButton);
    for (const float x : {302.0f, 310.0f, 319.0f}) { // nothing past the margin
        ImGui::GetIO().DisplaySize = ImVec2(320.0f, 500.0f);
        for (float y = 20.0f; y < two; y += 8.0f) {
            page.move(ImVec2(x, y));
            CHECK(ImGui::GetCurrentContext()->HoveredId == 0);
        }
    }
}

TEST_CASE("Page parts: a row with no label is under the row before it", "[ui][kit][page]") {
    Page page;
    Box first;
    Box second;
    bool on = true;
    page.body = [&] {
        (void)kit::fieldRow("Fit");
        (void)kit::check("One", &on);
        first.take();
        (void)kit::fieldRow("");
        (void)kit::check("Two", &on);
        second.take();
    };
    page.frames(3);
    CHECK(second.min.y >= first.max.y);
    CHECK(second.min.x == first.min.x);
}

TEST_CASE("Page parts: columns share the width and each keeps its cards", "[ui][kit][page]") {
    CHECK(kit::columnsFor(2560.0f) == 4);
    CHECK(kit::columnsFor(1440.0f) == 3);
    CHECK(kit::columnsFor(1280.0f) == 2);
    CHECK(kit::columnsFor(620.0f) == 1);
    Page page;
    Box a;
    Box b;
    page.body = [&] {
        if (kit::beginPageBody("##body")) {
            const float shares[] = {1.0f, 1.0f};
            if (kit::beginColumns("##columns", shares)) {
                (void)kit::beginCard({.id = "A", .title = "A", .startsOpen = false});
                kit::endCard();
                a.take();
                kit::nextColumn();
                (void)kit::beginCard({.id = "B", .title = "B", .startsOpen = false});
                kit::endCard();
                b.take();
                kit::endColumns();
            }
        }
        kit::endPageBody();
    };
    page.frames(4);
    CHECK_THAT(a.min.x, WithinAbs(kit::metrics().pageMargin, 1.0));
    CHECK_THAT(b.max.x, WithinAbs(900.0 - kit::metrics().pageMargin, 1.0));
    CHECK_THAT(b.min.x - a.max.x, WithinAbs(kit::metrics().columnGap, 1.0));
    CHECK_THAT(a.width(), WithinAbs(b.width(), 1.0));
    CHECK(a.min.y == b.min.y);
}

namespace {

// A pop-up with these buttons; what was pressed.
struct Asked {
    Page page;
    std::vector<kit::DialogButton> buttons;
    bool want = true;
    int pressed = -1;
    Box window;
    explicit Asked(std::vector<kit::DialogButton> b) : buttons(std::move(b)) {
        page.body = [this] {
            if (!kit::beginDialog(nullptr, "ask", "Save changes?##ask", want, 460.0f)) {
                return;
            }
            want = false;
            window = Box{ImGui::GetWindowPos(), ImVec2(ImGui::GetWindowPos().x + ImGui::GetWindowSize().x, ImGui::GetWindowPos().y + ImGui::GetWindowSize().y)};
            ImGui::TextUnformatted("\"My project\" has changes that are not saved.");
            const int did = kit::dialogFooter(buttons);
            pressed = did >= 0 ? did : pressed;
            kit::endDialog(nullptr, "ask", did >= 0);
        };
        page.frames(4);
        REQUIRE(window.width() == 460.0f);
    }
};

} // namespace

TEST_CASE("Pop-ups: Return does the main button, Escape and the close mark cancel", "[ui][kit][dialog][real-input]") {
    using R = kit::ButtonRole;
    const std::vector<kit::DialogButton> save = {{"Don't Save", R::Auxiliary}, {"Cancel", R::Cancel}, {"Save", R::Primary}};
    {
        Asked a(save);
        a.page.key(ImGuiKey_Enter);
        CHECK(a.pressed == 2);
    }
    {
        Asked a(save);
        a.page.key(ImGuiKey_Escape);
        CHECK(a.pressed == 1);
    }
    {
        Asked a(save);
        a.page.click(ImVec2(a.window.max.x - 27.0f, a.window.min.y + 29.0f));
        CHECK(a.pressed == 1);
    }
    {
        Asked a(save); // Don't Save is at the left, Save at the right
        a.page.click(ImVec2(a.window.min.x + 40.0f, a.window.max.y - 30.0f));
        CHECK(a.pressed == 0);
    }
    {
        Asked a(save);
        a.page.click(ImVec2(a.window.max.x - 40.0f, a.window.max.y - 30.0f));
        CHECK(a.pressed == 2);
    }
}

TEST_CASE("Pop-ups: Return and a click do not press a main button that can't be used yet", "[ui][kit][dialog][real-input]") {
    using R = kit::ButtonRole;
    Asked a({{"Cancel", R::Cancel}, {"Create", R::Primary, avgen::ui::session::Gate{avgen::ui::session::GateState::Disabled, "Name the project first", ""}}});
    a.page.key(ImGuiKey_Enter);
    CHECK(a.pressed == -1);
    a.page.click(ImVec2(a.window.max.x - 40.0f, a.window.max.y - 30.0f));
    CHECK(a.pressed == -1);
    a.buttons[1].gate = avgen::ui::session::Gate::ok();
    a.page.key(ImGuiKey_Enter);
    CHECK(a.pressed == 1);
}

TEST_CASE("Pop-ups: Return never presses a button that can't be undone", "[ui][kit][dialog][real-input]") {
    using R = kit::ButtonRole;
    Asked a({{"Cancel", R::Cancel}, {"Delete", R::Destructive}});
    a.page.key(ImGuiKey_Enter);
    CHECK(a.pressed == -1);
    a.page.click(ImVec2(a.window.max.x - 40.0f, a.window.max.y - 30.0f));
    CHECK(a.pressed == 1);
}

namespace {

void examplePage() {
    const session::Gate off{session::GateState::Disabled, "Not now", {}};
    const kit::PageAction actions[] = {{.label = "Test card", .icon = kit::icon::kGauge}, {.label = "Not now", .gate = off}, {.label = "Start projection", .kind = kit::ButtonKind::Primary, .icon = kit::icon::kPerform}};
    (void)kit::pageBar("##bar", "Show setup", "Studio Display, 60 Hz, Night Harbor", actions);
    const kit::PageAction fix[] = {{.label = "Look again"}};
    (void)kit::pageNotice("##note", kit::Tone::Warning, "The second display went away. The show goes on in this window.", fix);
    if (kit::beginPageBody("##body")) {
        const float shares[] = {1.0f, 1.0f};
        const bool two = kit::columnsFor(ImGui::GetContentRegionAvail().x) > 1;
        if (kit::beginColumns("##columns", std::span(shares).first(two ? 2 : 1))) {
            static float level = 0.62f;
            static bool on = true;
            static bool no = false;
            if (kit::beginCard({.id = "Stage", .title = "Stage", .state = {.text = "Studio Display", .dot = 1}})) {
                (void)kit::fieldRow("Display");
                if (kit::beginCombo("##display", "Studio Display")) {
                    ImGui::EndCombo();
                }
                (void)kit::fieldRow("Name");
                static char name[32] = "Night Harbor";
                ImGui::InputText("##name", name, sizeof(name));
                (void)kit::fieldRow("Brightness");
                (void)kit::slider("##level", &level, 0.0f, 1.0f, "%.2f");
                (void)kit::fieldRow("Input level");
                kit::meter(0.4f, "-18.2 dB");
                (void)kit::fieldRow("Fit");
                const kit::Segment fit[] = {{"Fill"}, {"Fit"}, {"Stretch", false}};
                (void)kit::segmented("##fit", fit, 3, 0);
                (void)kit::fieldRow("");
                (void)kit::check("Hide the pointer", &on);
                kit::formNext();
                (void)kit::check("Mirror it", &no);
                kit::textRow("Size", "3840 x 2160");
                (void)kit::button("Open");
                ImGui::SameLine();
                (void)kit::button("Can't now", {}, off);
                ImGui::SameLine();
                (void)kit::button("Delete", {.kind = kit::ButtonKind::Danger});
                if (kit::cardPart("Corners", "Corners", {.text = "Not moved"}, true)) {
                    kit::textRow("Top left", "0, 0");
                }
                (void)kit::cardPart("Color", "Color", {.text = "As it is"});
            }
            kit::endCard();
            if (two) {
                kit::nextColumn();
            }
            if (kit::beginCard({.id = "Songs", .title = "Songs", .state = {.text = "One is missing", .tone = kit::Tone::Warning}})) {
                const kit::RowMark marks[] = {{"##up", kit::icon::kUp, "Move up", off}, {"##down", kit::icon::kDown, "Move down"}, {"##remove", kit::icon::kClose, "Remove"}};
                (void)kit::listRow("1", {.name = "Night Harbor", .number = 1, .detail = "3:42", .first = true}, marks);
                (void)kit::listRow("2", {.name = "Slow Tide with a name that is far too long to fit on the line it is given", .number = 2, .detail = "4:10", .chosen = true}, marks);
                (void)kit::listRow("3", {.name = "Paper Birds", .number = 3, .detail = "missing", .tone = kit::Tone::Warning}, marks);
            }
            kit::endCard();
            if (kit::beginCard({.id = "Locked", .title = "Look", .state = {.text = "Locked"}, .locked = true})) {
                (void)kit::fieldRow("Brightness");
                (void)kit::slider("##level2", &level, 0.0f, 1.0f, "%.2f");
                (void)kit::check("Smoke", &on);
            }
            kit::endCard();
            if (kit::beginCard({.id = "Closed", .title = "MIDI", .state = {.text = "Nothing connected"}, .startsOpen = false})) {
            }
            kit::endCard();
            kit::endColumns();
        }
    }
    kit::endPageBody();
}

} // namespace

TEST_CASE("Page parts: pictures", "[.page-kit-look]") {
    const char* out = std::getenv("AVGEN_LOOK_DIR");
    REQUIRE(out != nullptr);
    const auto shot = [&](const char* name, bool light, ImVec2 size, const std::function<void()>& body) {
        Page page(size);
        page.look.open(light);
        page.body = body;
        page.frames(8);
        page.look.save(std::filesystem::path(out) / (std::string(name) + ".png"));
    };
    const auto asks = [] {
        examplePage();
        if (kit::beginDialog(nullptr, "live", "Go live##live", true, 560.0f)) {
            kit::beginDialogCard();
            kit::beginAnswer(kit::Answer::Asks, "Unsaved changes");
            (void)kit::button("Save and go live", {.size = kit::ButtonSize::Page});
            ImGui::SameLine();
            (void)kit::button("Go live unsaved", {.size = kit::ButtonSize::Page});
            kit::endAnswer();
            kit::beginAnswer(kit::Answer::Asks, "Claude is working", "\"Move the camera back a little at the start, so more of the cliff can be seen from the front of the island\"");
            (void)kit::button("Wait", {.size = kit::ButtonSize::Page});
            kit::endAnswer();
            kit::beginAnswer(kit::Answer::Says, "1 render will pause", "It carries on after the show");
            kit::endAnswer();
            kit::beginAnswer(kit::Answer::Good, "No edit in progress");
            kit::endAnswer();
            kit::endDialogCard();
            const kit::DialogButton buttons[] = {{"Cancel", kit::ButtonRole::Cancel}, {"Go live", kit::ButtonRole::Primary, session::Gate{session::GateState::Disabled, "Answer first", {}}}};
            (void)kit::dialogFooter(buttons);
            kit::endDialog(nullptr, "live", false);
        }
    };
    const auto form = [] {
        examplePage();
        if (kit::beginDialog(nullptr, "new", "New project##new", true, 460.0f)) {
            kit::beginDialogCard();
            static char name[32] = "Night garden";
            (void)kit::fieldRow("Name");
            ImGui::InputText("##name", name, sizeof(name));
            kit::textRow("Folder", "Documents / AV Gen");
            kit::endDialogCard();
            const kit::DialogButton buttons[] = {{"Don't Save", kit::ButtonRole::Auxiliary}, {"Cancel", kit::ButtonRole::Cancel}, {"Delete", kit::ButtonRole::Destructive}};
            (void)kit::dialogFooter(buttons);
            kit::endDialog(nullptr, "new", false);
        }
    };
    for (const bool light : {false, true}) {
        const std::string tail = light ? "-light" : "";
        shot(("1-page" + tail).c_str(), light, ImVec2(1100.0f, 660.0f), examplePage);
        shot(("2-answers" + tail).c_str(), light, ImVec2(1100.0f, 660.0f), asks);
        shot(("3-form" + tail).c_str(), light, ImVec2(1100.0f, 660.0f), form);
    }
    shot("4-narrow", false, ImVec2(320.0f, 900.0f), examplePage);
}

TEST_CASE("A number to type stands in the middle of its field, and a click and the keys change it", "[ui][page-kit][real-input]") {
    Page page(ImVec2(400.0f, 200.0f));
    int count = 1280;
    double seconds = 1.5;
    int size[2] = {1920, 1080};
    Box a, b;
    ImGuiWindow* w = nullptr;
    page.body = [&] {
        ImGui::SetCursorPos(ImVec2(20.0f, 20.0f));
        ImGui::SetNextItemWidth(120.0f);
        (void)kit::typed("##count", &count);
        a.take();
        ImGui::SetCursorPos(ImVec2(20.0f, 60.0f));
        ImGui::SetNextItemWidth(120.0f);
        (void)kit::typed("##seconds", &seconds, "%.2f s");
        b.take();
        ImGui::SetCursorPos(ImVec2(20.0f, 100.0f));
        ImGui::SetNextItemWidth(160.0f);
        (void)kit::typedPair("##size", size);
        w = ImGui::GetCurrentWindow();
    };
    page.frames(3);
    const ImU32 ink = palette().text;
    for (const Box& box : {a, b}) {
        ImRect words(ImVec2(FLT_MAX, FLT_MAX), ImVec2(-FLT_MAX, -FLT_MAX));
        for (const ImDrawVert& v : w->DrawList->VtxBuffer) {
            if (v.col == ink && v.pos.y > box.min.y && v.pos.y < box.max.y) {
                words.Add(v.pos);
            }
        }
        REQUIRE(words.Min.x < words.Max.x);
        CHECK_THAT(words.GetCenter().x, WithinAbs((box.min.x + box.max.x) * 0.5f, 3.0)); // a letter has a little room of its own
    }
    page.click(ImVec2((a.min.x + a.max.x) * 0.5f, (a.min.y + a.max.y) * 0.5f));
    for (int i = 0; i < 6; ++i) {
        page.key(ImGuiKey_End);
        page.key(ImGuiKey_Backspace);
    }
    ImGui::GetIO().AddInputCharactersUTF8("64");
    page.frames(2);
    page.key(ImGuiKey_Enter);
    CHECK(count == 64);
    CHECK(seconds == 1.5);
    CHECK(size[1] == 1080);
}
