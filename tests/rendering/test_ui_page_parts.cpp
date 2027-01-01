// The parts of Render, Overview and Home (ui/kit/page_parts.hpp) and the page bar with a running thing in it, with REAL
// ImGui mouse input. No window, no GPU.

#include "rendering/ui_page.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/page_parts.hpp"
#include "ui/kit/tokens.hpp"

#include <array>
#include <string>

using namespace avgen;
using namespace avgen::ui;

namespace {

void window(const std::function<void()>& body) {
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::Begin("parts", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings);
    ImGui::PopStyleVar();
    body();
    ImGui::End();
}

} // namespace

TEST_CASE("A page bar with something running keeps its meter and its stop mark when it is narrow", "[render][ui][page-parts]") {
    for (const float width : {1440.0f, 620.0f}) {
        CAPTURE(width);
        testui::Page page(ImVec2(width, 200.0f));
        int pressed = -1;
        int last = -1;
        page.body = [&] {
            window([&] {
                const kit::RowMark stop{.id = "##stop", .glyph = kit::icon::kClose, .tooltip = "Stop"};
                const std::array<kit::PageAction, 2> actions{{
                    {.label = "Add to queue", .icon = kit::icon::kQueueAdd, .wordless = true},
                    {.label = "Render", .kind = kit::ButtonKind::Primary, .icon = kit::icon::kRender},
                }};
                pressed = kit::pageBar("##bar", "Render",
                                       {.icon = kit::icon::kRender, .text = "Rendering the whole song", .fraction = 0.34f,
                                        .rest = "3 waiting", .stop = &stop},
                                       actions);
                last = pressed != -1 ? pressed : last;
            });
        };
        page.frames(4);
        CHECK(page.cut().empty());
        CHECK(page.shows("34%"));
        CHECK(page.shows("3 waiting") == (width > 1000.0f));
        CHECK(page.shows("Add to queue") == (width > 1000.0f)); // its mark alone, still the same button
        page.click("##stop");
        CHECK(last == kit::kRunStopped);
        page.click("Add to queue");
        CHECK(last == 0);
        page.click("Render");
        CHECK(last == 1);
    }
}

TEST_CASE("A tall row says which of its marks and buttons was pressed", "[render][ui][page-parts]") {
    for (const float width : {500.0f, 300.0f}) {
        CAPTURE(width);
        testui::Page page(ImVec2(width, 300.0f));
        int last = -1;
        page.body = [&] {
            window([&] {
                const std::array<kit::RowMark, 2> marks{{{.id = "##show", .glyph = kit::icon::kFolderOpen},
                                                         {.id = "##copy", .glyph = kit::icon::kCopy}}};
                const std::array<kit::PageAction, 1> buttons{{{.label = "Find it..."}}};
                const kit::Picture none{.mark = kit::icon::kNoPicture};
                if (const int hit = kit::tallRow("file", {.name = "a-long-name-for-a-file-that-was-rendered.mp4", .under = "Video, 13,320 frames",
                                                          .third = "30 Dec, 21:14", .thirdEnd = "older version", .picture = &none, .first = true},
                                                 marks);
                    hit != -1) {
                    last = hit;
                }
                if (const int hit = kit::tallRow("wrong", {.name = "A texture is missing", .under = "assets/textures/wet-stone.png",
                                                           .icon = kit::icon::kWarning},
                                                 marks, buttons);
                    hit != -1) {
                    last = 10 + hit;
                }
                (void)kit::tallRow("job", {.name = "Whole song, video", .under = "4,529 of 13,320 frames", .progress = 0.34f});
            });
        };
        page.frames(4);
        CHECK(page.cut().empty());
        CHECK(page.shows("34%"));
        page.click("##copy");
        CHECK(last == 1);
        page.click("##show", 1);
        CHECK(last == 10);
        page.click("Find it...");
        CHECK(last == 12);
    }
}

TEST_CASE("A project's card opens the project, and its buttons do not", "[render][ui][page-parts]") {
    testui::Page page(ImVec2(700.0f, 400.0f));
    int last = -1;
    page.body = [&] {
        window([&] {
            const std::array<kit::PageAction, 2> buttons{{{.label = "Find it..."}, {.label = "Remove"}}};
            if (const int hit = kit::pictureCard("##recent", 300.0f, {.name = "Old Sketch", .under = "Not found in ~/Shows",
                                                                      .underTone = kit::Tone::Warning, .picture = {.mark = kit::icon::kNoPicture}},
                                                 buttons);
                hit != -1) {
                last = hit;
            }
            kit::wordmark(210.0f);
        });
    };
    page.frames(4);
    CHECK(page.cut().empty());
    page.click("##recent");
    CHECK(last == kit::kRowPressed);
    last = -1;
    page.click("Remove");
    CHECK(last == 1);
    page.click("Find it...");
    CHECK(last == 0);
}
