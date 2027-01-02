// ADR-3425, ADR-3423: the message box by REAL ImGui mouse and keyboard input through the real Create workspace: the line
// that says why the agents can't work here, the gate on Send and Enter, Save a Copy keeping what was written, the line
// about outside files, and Cmd+V with pictures. Headless ImGui: no window, no GPU. Claude Code is the stand-in.
//
// The clipboard is never this computer's: pictures come from a stand-in Pasteboard, and ImGui's own clipboard functions
// are replaced before anything reads them.

#include "rendering/create_studio.hpp"

using namespace testui::create;

namespace {

constexpr const char* kCannotChange = "The agents can't work here: this folder can't be changed.";

} // namespace

TEST_CASE("Create: with a folder the agents can't work in, words can be typed and nothing is sent", "[ui][chat-access][real-input]") {
    Studio s;
    s.access = ws::agentAccessFor({false, {}, false, true});
    s.frames(4);
    CHECK(s.shows(kCannotChange));
    REQUIRE(s.clickBox());
    s.type("make it blue");
    CHECK(s.create.draft() == "make it blue");
    s.key(ImGuiKey_Enter);
    CHECK(s.plane.currentTask() == nullptr);
    CHECK(s.create.draft() == "make it blue");
    CHECK(s.over("Send")); // there, to be seen
    CHECK_FALSE(s.click("Send"));
    CHECK(s.plane.currentTask() == nullptr);

    // Writable again: the same words go with Enter.
    s.access = {};
    s.frames(4);
    CHECK_FALSE(s.shows(kCannotChange));
    REQUIRE(s.clickBox());
    s.key(ImGuiKey_Enter);
    REQUIRE(s.sent());
    REQUIRE(s.claude.userMessages().size() == 1);
    CHECK(s.claude.userMessages()[0].find("make it blue") != std::string::npos);
}

TEST_CASE("Create: Esc leaves the message box and keeps what was written", "[ui][message-box][real-input]") {
    Studio s;
    REQUIRE(s.clickBox());
    s.type("make it blue");
    s.key(ImGuiKey_Escape);
    CHECK(s.create.draft() == "make it blue");
    CHECK(ImGui::GetActiveID() == 0);
    s.key(ImGuiKey_Escape);
    CHECK(s.create.draft() == "make it blue");

    // Written in two goes: neither is lost.
    REQUIRE(s.clickBox());
    s.key(ImGuiKey_End);
    s.type(" and wide");
    s.key(ImGuiKey_Escape);
    CHECK(s.create.draft() == "make it blue and wide");
    REQUIRE(s.clickBox());
    s.key(ImGuiKey_Enter);
    REQUIRE(s.sent());
    REQUIRE(s.claude.userMessages().size() == 1);
    CHECK(s.claude.userMessages()[0].starts_with("make it blue and wide"));
}

TEST_CASE("Create: Save a Copy keeps the words and the attachments, and sending works at once", "[ui][chat-access][real-input]") {
    Studio s;
    REQUIRE(s.engine.saveProject(s.project / "project.json").has_value());
    s.frames(4);
    std::ofstream(s.root / "brief.txt") << "warm light";
    REQUIRE(s.create.attachFiles({(s.root / "brief.txt").string()}));
    const fs::path copy = s.root / "Second.avgen";
    s.accessNow = [&] {
        return s.store.session.project.folder == s.project.string() ? ws::agentAccessFor({false, {}, false, true}) : ws::AgentAccess{};
    };
    s.saveCopy = [&] {
        fs::create_directories(copy);
        REQUIRE(s.engine.saveProjectAs(copy / "project.json", {}).has_value());
        (void)s.store.applyInfo(opened(copy));
    };
    s.frames(4);
    REQUIRE(s.clickBox());
    s.type("make it blue");
    REQUIRE(s.click("Save a Copy..."));
    CHECK(s.saves == 1);
    s.frames(6);
    CHECK(s.create.draft() == "make it blue");
    CHECK(s.create.attachments() == std::vector<std::string>{"references/brief.txt"});
    CHECK(fs::exists(copy / "references" / "brief.txt"));
    CHECK_FALSE(s.shows(kCannotChange));
    REQUIRE(s.clickBox());
    s.key(ImGuiKey_Enter);
    REQUIRE(s.sent());
    REQUIRE(s.claude.userMessages().size() == 1);
    CHECK(s.claude.userMessages()[0].find("make it blue") != std::string::npos);
    CHECK(s.claude.userMessages()[0].find("brief.txt") != std::string::npos);
}

TEST_CASE("Create: another project opened does not take the last one's words with it", "[ui][chat-access][real-input]") {
    Studio s;
    REQUIRE(s.clickBox());
    s.type("only for the first");
    const fs::path other = s.root / "Other.avgen";
    fs::create_directories(other);
    s.engine.newProject();
    (void)s.store.applyInfo(opened(other));
    s.frames(6);
    CHECK(s.create.draft().empty());
}

TEST_CASE("Create: outside files are a warning that can be put away, and sending stays possible", "[ui][chat-access][real-input]") {
    Studio s;
    s.access.outside = 3;
    s.access.importable = true;
    s.frames(4);
    const std::string three = "3 files are outside this project, so the agents may not be able to open them.";
    CHECK(s.shows(three));
    REQUIRE(s.click("Import into Project"));
    CHECK(s.imports == 1);
    REQUIRE(s.click("##outside-dismiss"));
    CHECK_FALSE(s.shows(three));
    s.access.outside = 4; // another count: said again
    s.frames(3);
    CHECK(s.shows("4 files are outside this project"));
    s.access.importable = false;
    s.frames(3);
    CHECK_FALSE(s.over("Import into Project"));
    REQUIRE(s.clickBox());
    s.type("go on");
    s.key(ImGuiKey_Enter);
    REQUIRE(s.sent());
    CHECK(s.claude.userMessages().size() == 1);
}

TEST_CASE("Create: Cmd+V attaches the picture on the clipboard and leaves the words", "[ui][chat-access][paste][real-input]") {
    Studio s;
    s.board.contents.picture = true;
    s.board.contents.text = "https://example.com/cat.png"; // as a browser may
    s.board.bytes = platform::PasteboardPicture{s.picture(), "png"};
    s.clipboard = s.board.contents.text;

    s.command(ImGuiKey_V); // the box is not focused
    CHECK(s.create.attachments().empty());

    REQUIRE(s.clickBox());
    s.type("like this ");
    s.command(ImGuiKey_V, 90); // held long enough to repeat
    CHECK(s.create.attachments() == std::vector<std::string>{"references/Pasted picture 1.png"});
    CHECK(s.create.draft() == "like this ");
    CHECK(fs::file_size(s.project / "references" / "Pasted picture 1.png") == s.board.bytes->bytes.size());
    s.command(ImGuiKey_V);
    CHECK(s.create.attachments().size() == 2);
    s.type("and this");
    CHECK(s.create.draft() == "like this and this");
    s.command(ImGuiKey_Z);
    CHECK(s.create.draft() != "like this and this"); // undo still works on the words
    CHECK(s.create.attachments().size() == 2);
}

TEST_CASE("Create: Cmd+V with words on the clipboard pastes the words", "[ui][chat-access][paste][real-input]") {
    Studio s;
    s.board.contents.text = "a slower drift";
    s.clipboard = s.board.contents.text;
    REQUIRE(s.clickBox());
    s.command(ImGuiKey_V);
    CHECK(s.create.draft() == "a slower drift");
    CHECK(s.create.attachments().empty());
}

TEST_CASE("Create: copied picture files are attached, and a picture that cannot be read says so", "[ui][chat-access][paste][real-input]") {
    Studio s;
    const std::vector<std::uint8_t> bytes = s.picture();
    fs::copy_file(s.root / "source.png", s.root / "one.png");
    fs::copy_file(s.root / "source.png", s.root / "two.png");
    REQUIRE(s.clickBox());
    s.type("these");
    s.board.contents.files = {s.root / "one.png", s.root / "two.png"};
    s.board.contents.text = "one.png\rtwo.png";
    s.clipboard = s.board.contents.text;
    s.command(ImGuiKey_V);
    CHECK(s.create.attachments() == std::vector<std::string>{"references/one.png", "references/two.png"});
    CHECK(s.create.draft() == "these");

    s.board.contents = {};
    s.board.contents.picture = true;
    s.board.bytes.reset();
    s.clipboard.clear();
    s.command(ImGuiKey_V);
    CHECK(s.shows("The picture on the clipboard could not be read."));
    CHECK(s.create.draft() == "these");
    CHECK(s.create.attachments().size() == 2);

    // Edit > Paste takes the same way.
    s.board.bytes = platform::PasteboardPicture{bytes, "png"};
    CHECK(s.create.pasteFromMenu());
    CHECK(s.create.attachments().size() == 3);
    s.board.contents = {};
    s.board.contents.text = " and words";
    CHECK(s.create.pasteFromMenu());
    s.frames(3);
    CHECK(s.create.draft() == "these and words");
}

TEST_CASE("Bytes that are no picture are not made into a PNG", "[ui][chat-access][paste]") {
    Studio s;
    const auto ok = platform::pictureAsPng(s.picture());
    REQUIRE(ok.has_value());
    CHECK(assets::imageSizeFromMemory(*ok)->width == 64);
    const std::vector<std::uint8_t> junk{'n', 'o', 't', ' ', 'a', ' ', 'p', 'i', 'c', 't', 'u', 'r', 'e'};
    CHECK_FALSE(platform::pictureAsPng(junk).has_value());
}

// `[.chat-access-look]` (hidden): each state of the message box in both themes, into PNGs.
// AVGEN_LOOK_DIR=<folder> avgen_render_tests '[chat-access-look]'.
TEST_CASE("Create: pictures of the message box's states", "[.chat-access-look]") {
    const char* out = std::getenv("AVGEN_LOOK_DIR");
    REQUIRE(out != nullptr);
    for (const bool light : {false, true}) {
        const auto shot = [&](const char* name, const std::function<void(Studio&)>& arrange) {
            Studio s;
            s.look.open(light);
            s.frames(6);
            arrange(s);
            ImGui::GetIO().AddMousePosEvent(-1.0f, -1.0f);
            s.frames(8);
            s.look.save(fs::path(out) / fmt::format("{}-{}.png", name, light ? "light" : "dark"));
        };
        const auto words = [](Studio& s) {
            REQUIRE(s.clickBox());
            s.type("Warm the horizon a little and slow the drift.");
        };
        shot("folder-cannot-be-changed", [&](Studio& s) {
            words(s);
            s.access = ws::agentAccessFor({false, {}, false, true});
        });
        shot("closed-folder", [&](Studio& s) {
            words(s);
            s.access = ws::agentAccessFor({false, {}, true, false});
        });
        shot("moved-or-deleted", [&](Studio& s) {
            words(s);
            s.access = ws::agentAccessFor({true, {}, false, true});
        });
        shot("about-to-follow", [&](Studio& s) {
            words(s);
            s.access = ws::agentAccessFor({true, "the render ends", false, true});
        });
        shot("outside-files", [&](Studio& s) {
            words(s);
            s.access.outside = 3;
            s.access.importable = true;
        });
        shot("pasted-pictures", [&](Studio& s) {
            words(s);
            s.board.contents.picture = true;
            s.board.bytes = platform::PasteboardPicture{s.picture(), "png"};
            s.command(ImGuiKey_V);
            s.command(ImGuiKey_V);
        });
    }
}
