// The message box in Create by REAL ImGui mouse and keyboard input: one field with its controls on its bottom row, how tall
// it is, its scroll bar, what each control does, and that it holds together in a narrow column with a long account name. Headless ImGui: no window, no GPU. Claude Code is the stand-in.

#include "rendering/create_studio.hpp"

#include <algorithm>

using namespace testui::create;

namespace {

const std::string kStop = fmt::format("{}##composer-stop", ui::kit::icon::kClose);

struct Area {
    float x0 = 0.0f, y0 = 0.0f, x1 = 0.0f, y1 = 0.0f;
    [[nodiscard]] float midY() const { return (y0 + y1) * 0.5f; }
    [[nodiscard]] float height() const { return y1 - y0; }
};

// Where a control can be clicked: the pointer walks out from inside it, a point at a time.
Area areaOf(Studio& s, const char* label) {
    REQUIRE(s.over(label));
    const ImVec2 at = ImGui::GetIO().MousePos;
    const ImGuiID id = ImGui::GetCurrentContext()->HoveredId;
    const auto walk = [&](float dx, float dy) {
        ImVec2 p = at;
        while (true) {
            ImGui::GetIO().AddMousePosEvent(p.x + dx, p.y + dy);
            s.frame();
            if (ImGui::GetCurrentContext()->HoveredId != id) {
                return p;
            }
            p = ImVec2(p.x + dx, p.y + dy);
        }
    };
    return {walk(-1, 0).x, walk(0, -1).y, walk(1, 0).x, walk(0, 1).y};
}

// The text's own area (a multi-line field is a window inside its parent).
ImGuiWindow* textWindow() {
    for (ImGuiWindow* w : ImGui::GetCurrentContext()->Windows) {
        if (w->WasActive && std::string_view(w->Name).find("##message") != std::string_view::npos) {
            return w;
        }
    }
    return nullptr;
}
Area textArea() {
    const ImGuiWindow* w = textWindow();
    REQUIRE(w != nullptr);
    const ImRect& r = w->OuterRectClipped; // what shows of it
    return {r.Min.x, r.Min.y, r.Max.x, r.Max.y};
}

std::string lines(int n) {
    std::string out;
    for (int i = 0; i < n; ++i) {
        out += fmt::format("line {}\n", i + 1);
    }
    return out;
}

void longAccount(Studio& s, std::string label) {
    s.create.accounts = [label = std::move(label)] {
        ws::AccountChoice a;
        a.id = "test";
        a.label = label;
        a.signedIn = a.active = true;
        return std::vector<ws::AccountChoice>{a};
    };
}

void stopTask(Studio& s) {
    if (s.plane.currentTask() != nullptr && !s.plane.currentTask()->finished()) {
        s.plane.cancelCurrentTask();
        (void)s.sent();
    }
}

} // namespace

TEST_CASE("Create: the message box's controls are on one line with the text, the stop X before Send", "[ui][composer][real-input]") {
    Studio s;
    REQUIRE(s.clickBox());
    s.type("make it blue");
    const Area text = textArea();
    const Area attach = areaOf(s, "Attach");
    const Area stop = areaOf(s, kStop.c_str());
    const Area send = areaOf(s, "Send");
    for (const Area& a : {attach, stop, send}) {
        CHECK(std::abs(a.midY() - text.midY()) <= 1.5f);
        CHECK(std::abs(a.height() - send.height()) <= 1.0f);
        CHECK(a.height() >= 24.0f);
    }
    CHECK(attach.x1 <= text.x0 + 1.0f);
    CHECK(text.x1 < stop.x0);
    CHECK(stop.x1 < send.x0);
}

TEST_CASE("Create: the message box starts one line tall, grows with its words to ten lines, then scrolls", "[ui][composer][real-input]") {
    Studio s;
    REQUIRE(s.clickBox());
    const float line = ImGui::GetFontSize();
    const Area start = textArea();
    const Area sendBefore = areaOf(s, "Send");
    REQUIRE(s.clickBox());
    CHECK(start.height() >= line);
    CHECK(start.height() < line * 3.0f);
    s.type("one line");
    CHECK(textArea().height() == start.height());
    s.command(ImGuiKey_A);
    s.type(lines(5).c_str()); // and the empty one after it
    const Area six = textArea();
    CHECK(std::abs(six.height() - (start.height() + line * 5.0f)) <= 1.0f);
    CHECK(textWindow()->ScrollMax.y <= 0.5f);     // all of it shows
    CHECK(std::abs(six.y1 - start.y1) <= 1.0f);   // it grows upwards
    s.type(lines(30).c_str());
    const float most = textArea().height();
    CHECK(std::abs(most - (start.height() + line * 9.0f)) <= 1.0f);
    CHECK(textWindow()->ScrollMax.y > 100.0f);
    CHECK(textWindow()->Scroll.y > 100.0f); // what is being typed is in view
    s.type(lines(200).c_str());
    CHECK(textArea().height() == most);
    const Area sendNow = areaOf(s, "Send"); // the bar is there, and nothing moved
    CHECK(sendNow.x0 == sendBefore.x0);
    CHECK(sendNow.x1 == sendBefore.x1);
    CHECK(sendNow.y0 == sendBefore.y0);
    REQUIRE(s.click("Send"));
    CHECK(s.create.draft().empty());
    CHECK(textArea().height() == start.height());
    REQUIRE(s.sent());
    CHECK(textArea().height() == start.height());
}

// The window tests ask how tall the box is between two frames, when there is no window to ask.
TEST_CASE("Create: a whole spec pasted into the message box arrives whole, and its height can be asked between frames", "[ui][composer][real-input]") {
    Studio s;
    REQUIRE(s.clickBox());
    const float start = s.create.composerBoxHeightNow();
    CHECK(start == textArea().height());
    std::string spec;
    for (int i = 0; spec.size() < 24000; ++i) {
        spec += fmt::format("{}. The scene needs a slow dolly through the ridge, with the bass driving the fog.\n", i);
    }
    ImGui::SetClipboardText(spec.c_str());
    s.command(ImGuiKey_V);
    for (int i = 0; i < 4; ++i) {
        s.frame();
    }
    CHECK(s.create.draft() == spec);
    CHECK(s.create.composerBoxHeightNow() == textArea().height());
    CHECK(s.create.composerBoxHeightNow() > start + ImGui::GetFontSize() * 5.0f);
}

TEST_CASE("Create: a new line in the message box is in sight at once, and nothing scrolls while the box grows", "[ui][composer][real-input]") {
    Studio s;
    REQUIRE(s.clickBox());
    ImGuiIO& io = ImGui::GetIO();
    for (int i = 0; i < 9; ++i) {
        io.AddInputCharactersUTF8("x\n");
        for (int k = 0; k < 3; ++k) {
            s.frame();
            CAPTURE(i, k);
            CHECK(textWindow()->Scroll.y == 0.0f);
        }
    }
}

TEST_CASE("Create: long words wrap in the message box, and it grows for them too", "[ui][composer][real-input]") {
    Studio s;
    REQUIRE(s.clickBox());
    const float start = textArea().height();
    std::string words;
    for (int i = 0; i < 60; ++i) {
        words += "slower drift ";
    }
    s.type(words.c_str());
    CHECK(textArea().height() > start + ImGui::GetFontSize());
    CHECK(textWindow()->ScrollMax.y <= 0.5f);
}

TEST_CASE("Create: the message box scrolls by the wheel and by its bar, right of Send, and keeps the keyboard", "[ui][composer][real-input]") {
    Studio s;
    REQUIRE(s.clickBox());
    s.type(lines(40).c_str());
    const Area text = textArea();
    const Area send = areaOf(s, "Send");
    ImGuiIO& io = ImGui::GetIO();
    const float bottom = textWindow()->Scroll.y;
    REQUIRE(bottom > 100.0f);
    // The wheel, over the words and then over Send.
    io.AddMousePosEvent((text.x0 + text.x1) * 0.5f, text.midY());
    s.frame();
    io.AddMouseWheelEvent(0.0f, 1.0f);
    s.frames(8);
    const float wheeled = textWindow()->Scroll.y;
    CHECK(wheeled < bottom);
    // The bar: a press under its grab is a page down; then the grab is held and drawn to the top.
    const float x = send.x1 + 6.0f;
    io.AddMousePosEvent(x, send.y1 - 4.0f);
    s.frames(2);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    s.frames(2);
    CHECK(textWindow()->Scroll.y > wheeled);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    s.frames(30); // long enough not to be a double click
    REQUIRE(textWindow()->Scroll.y == bottom);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    s.frames(2);
    io.AddMousePosEvent(x, text.midY());
    s.frames(2);
    const float middle = textWindow()->Scroll.y;
    CHECK(middle < bottom);
    CHECK(middle > 0.0f);
    io.AddMousePosEvent(x, text.y0 - 20.0f);
    s.frames(2);
    CHECK(textWindow()->Scroll.y == 0.0f);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    s.frames(4);
    CHECK(textWindow()->Scroll.y == 0.0f);
    const std::string before = s.create.draft();
    s.type("!");
    CHECK(s.create.draft().size() == before.size() + 1);
}

TEST_CASE("Create: a tall window does not make the message box's limit taller", "[ui][composer][real-input]") {
    const auto tallest = [](float window) {
        Studio s;
        ImGui::GetIO().DisplaySize = ImVec2(1280.0f, window);
        s.frames(6);
        REQUIRE(s.clickBox());
        s.type(lines(80).c_str());
        s.frames(4);
        return textArea().height();
    };
    CHECK(tallest(900.0f) == tallest(1600.0f));
}

TEST_CASE("Create: Enter sends and Shift+Enter adds a line", "[ui][composer][real-input]") {
    Studio s;
    REQUIRE(s.clickBox());
    s.type("first");
    ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, true);
    s.key(ImGuiKey_Enter);
    ImGui::GetIO().AddKeyEvent(ImGuiMod_Shift, false);
    s.frames(2);
    s.type("second");
    CHECK(s.create.draft() == "first\nsecond");
    CHECK(s.plane.currentTask() == nullptr);
    s.key(ImGuiKey_Enter);
    REQUIRE(s.sent());
    REQUIRE(s.claude.userMessages().size() == 1);
    CHECK(s.claude.userMessages()[0].find("first\nsecond") != std::string::npos);
    // The box still has the keyboard.
    s.type("next");
    CHECK(s.create.draft() == "next");
}

TEST_CASE("Create: Attach opens the file picker, and what is chosen shows in the message box until its X", "[ui][composer][real-input]") {
    Studio s;
    std::ofstream(s.root / "brief.txt") << "warm light";
    int asked = 0;
    s.create.pickFiles = [&](std::function<void(std::vector<std::string>)> done) {
        ++asked;
        done({(s.root / "brief.txt").string()});
    };
    const Area before = textArea();
    REQUIRE(s.click("Attach"));
    CHECK(asked == 1);
    CHECK(s.create.attachments() == std::vector<std::string>{"references/brief.txt"});
    CHECK(textArea().height() == before.height());
    const Area remove = areaOf(s, ui::kit::icon::kClose);
    CHECK(remove.height() >= 16.0f);
    REQUIRE(s.click(ui::kit::icon::kClose));
    CHECK(s.create.attachments().empty());
    CHECK_FALSE(s.over(ui::kit::icon::kClose));
}

TEST_CASE("Create: many attachments wrap inside the message box", "[ui][composer][real-input]") {
    Studio s;
    std::vector<std::string> files;
    for (int i = 0; i < 7; ++i) {
        const fs::path f = s.root / fmt::format("a reference with quite a long name number {}.txt", i);
        std::ofstream(f) << "x";
        files.push_back(f.string());
    }
    REQUIRE(s.create.attachFiles(files));
    s.frames(4);
    const Area send = areaOf(s, "Send");
    // Every one of them can be taken away again: none is past the edge.
    for (int left = 7; left > 0; --left) {
        REQUIRE(s.create.attachments().size() == static_cast<std::size_t>(left));
        REQUIRE(s.click(ui::kit::icon::kClose));
        CHECK(ImGui::GetIO().MousePos.x <= send.x1);
    }
    CHECK(s.create.attachments().empty());
}

TEST_CASE("Create: Send and the stop X are always there, off when they can do nothing", "[ui][composer][real-input]") {
    Studio s;
    s.claude.script({fake::Turn{"Slow.", {}, {}, {{"delayMs", 20000}}}, fake::Turn{"Done."}});
    CHECK(s.over("Send"));
    CHECK_FALSE(s.click("Send")); // nothing to send
    CHECK(s.over(kStop.c_str()));
    CHECK_FALSE(s.click(kStop.c_str())); // nothing runs
    REQUIRE(s.clickBox());
    s.type("take your time");
    const Area send = areaOf(s, "Send");
    REQUIRE(s.click("Send"));
    REQUIRE(s.plane.currentTask() != nullptr);
    REQUIRE_FALSE(s.plane.currentTask()->finished());
    CHECK_FALSE(s.click("Send"));
    const Area sendNow = areaOf(s, "Send");
    CHECK(std::abs(sendNow.x0 - send.x0) <= 1.0f); // neither moved
    CHECK(std::abs(sendNow.y0 - send.y0) <= 1.0f);
    REQUIRE(s.clickBox());
    s.type("and one more thing"); // words can go while it works
    CHECK(s.over("Send"));
    CHECK_FALSE(ImGui::GetCurrentContext()->HoveredIdIsDisabled);
    REQUIRE(s.click(kStop.c_str()));
    REQUIRE(s.sent());
    CHECK_FALSE(s.plane.currentTask()->outcome().success);
    CHECK(s.create.draft() == "and one more thing");
}

TEST_CASE("Create: a click on the empty part of the message box puts the keyboard in it", "[ui][composer][real-input]") {
    Studio s;
    REQUIRE(s.clickBox());
    s.type(lines(6).c_str());
    const Area send = areaOf(s, "Send");
    ImGui::GetIO().AddMousePosEvent(send.x0, 60.0f); // the conversation
    s.frame();
    s.press();
    const std::string before = s.create.draft();
    s.type("x");
    REQUIRE(s.create.draft() == before);
    ImGui::GetIO().AddMousePosEvent((send.x0 + send.x1) * 0.5f, send.y0 - 24.0f); // over Send, beside the words
    s.frame();
    s.press();
    s.type("x");
    CHECK(s.create.draft().size() == before.size() + 1);
}

TEST_CASE("Create: the account and the model are under the message box, and the keys are in Send's tooltip", "[ui][composer][real-input]") {
    Studio s;
    longAccount(s, "work");
    s.frames(3);
    CHECK(s.shows("work \xc2\xb7 Opus"));
    CHECK_FALSE(s.shows("Runs Claude Code"));
    CHECK_FALSE(s.shows("Shift+Enter"));
    REQUIRE(s.clickBox());
    s.type("go");
    REQUIRE(s.over("Send"));
    s.frames(60);
    CHECK(s.shows("Shift+Enter adds a line"));
}

TEST_CASE("Create: a narrow message box with a long account name keeps every control", "[ui][composer][real-input]") {
    Studio s;
    longAccount(s, "a.very.long.account.name.for.the.studio@example-company.com");
    for (const float width : {900.0f, 560.0f, 420.0f}) {
        CAPTURE(width);
        ImGui::GetIO().DisplaySize = ImVec2(width, 900.0f);
        s.frames(8);
        const Area text = textArea();
        const Area attach = areaOf(s, "Attach");
        const Area stop = areaOf(s, kStop.c_str());
        const Area send = areaOf(s, "Send");
        CHECK(attach.x1 <= text.x0 + 1.0f);
        CHECK(text.x1 < stop.x0);
        CHECK(stop.x1 < send.x0);
        CHECK(send.x1 < ImGui::FindWindowByName("###create.thread")->InnerRect.Max.x);
        CHECK(std::abs(stop.midY() - send.midY()) <= 1.0f);
        CHECK(text.x1 - text.x0 >= 40.0f);
    }
}

// `[.composer-look]` (hidden): the message box in each state, into PNGs.
// AVGEN_LOOK_DIR=<folder> avgen_render_tests '[.composer-look]'.
TEST_CASE("Create: pictures of the message box", "[.composer-look]") {
    const char* out = std::getenv("AVGEN_LOOK_DIR");
    REQUIRE(out != nullptr);
    const auto shot = [&](const char* name, bool light, float width, const std::function<void(Studio&)>& arrange) {
        Studio s;
        ImGui::GetIO().DisplaySize = ImVec2(width, 800.0f);
        longAccount(s, "work");
        s.look.open(light);
        s.frames(6);
        arrange(s);
        s.frames(8);
        s.look.save(fs::path(out) / fmt::format("{}.png", name));
        stopTask(s);
    };
    const auto away = [] { ImGui::GetIO().AddMousePosEvent(-1.0f, -1.0f); };
    const auto words = [&](Studio& s) {
        REQUIRE(s.clickBox());
        s.type("Warm the horizon a little and slow the drift.");
        away();
    };
    const auto working = [&](Studio& s) {
        s.claude.script({fake::Turn{"Slow.", {}, {}, {{"delayMs", 20000}}}});
        REQUIRE(s.clickBox());
        s.type("Warm the horizon a little and slow the drift.");
        s.key(ImGuiKey_Enter);
        away();
    };
    const auto attach = [&](Studio& s) {
        for (const char* f : {"mood board.txt", "a longer reference with a long name.txt", "palette.txt"}) {
            std::ofstream(s.root / f) << "x";
            REQUIRE(s.create.attachFiles({(s.root / f).string()}));
        }
        words(s);
    };
    shot("01-empty", false, 1280.0f, [&](Studio&) { away(); });
    shot("02-typed", false, 1280.0f, words);
    shot("03-long-text", false, 1280.0f, [&](Studio& s) {
        REQUIRE(s.clickBox());
        s.type(lines(40).c_str());
        away();
    });
    shot("04-agent-working", false, 1280.0f, working);
    shot("05-agent-working-typed", false, 1280.0f, [&](Studio& s) {
        working(s);
        words(s);
    });
    shot("06-with-attachments", false, 1280.0f, attach);
    shot("07-narrow-long-account", false, 560.0f, [&](Studio& s) {
        longAccount(s, "a.very.long.account.name.for.the.studio@example-company.com");
        attach(s);
    });
    shot("08-folder-warning", false, 1280.0f, [&](Studio& s) {
        words(s);
        s.access = ws::agentAccessFor({false, {}, false, true});
    });
    shot("09-outside-files", false, 1280.0f, [&](Studio& s) {
        words(s);
        s.access.outside = 3;
        s.access.importable = true;
    });
    shot("10-usage-limit", false, 1280.0f, [&](Studio& s) {
        words(s);
        (void)s.create.captureOpen("create-weekly:0.9");
    });
    shot("11-signed-out", false, 1280.0f, [&](Studio& s) {
        s.plane.setClaude({});
        away();
    });
    shot("12-light-empty", true, 1280.0f, [&](Studio&) { away(); });
    shot("13-light-typed", true, 1280.0f, words);
    shot("14-light-agent-working", true, 1280.0f, working);
    shot("15-light-attachments", true, 1280.0f, attach);
}
