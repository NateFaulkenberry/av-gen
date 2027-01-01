// ADR-3425, ADR-3423: the message box by REAL ImGui mouse and keyboard input through the real Create workspace: the line
// that says why the agents can't work here, the gate on Send and Enter, Save a Copy keeping what was written, the line
// about outside files, and Cmd+V with pictures. Headless ImGui: no window, no GPU. Claude Code is the stand-in.
//
// The clipboard is never this computer's: pictures come from a stand-in Pasteboard, and ImGui's own clipboard functions
// are replaced before anything reads them.

#include "ai/control_plane.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "assets/image.hpp"
#include "integration/fake_claude_rig.hpp"
#include "platform/pasteboard.hpp"
#include "rendering/ui_picture.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/shell/command_table.hpp"
#include "ui/studio/store.hpp"
#include "ui/workspace/create_workspace.hpp"

#include <catch2/catch_test_macros.hpp>

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <thread>
#include <unistd.h>

using namespace avgen;
namespace fs = std::filesystem;
namespace ws = avgen::ui::workspace;

namespace {

struct FakePasteboard : platform::Pasteboard {
    platform::PasteboardContents contents;
    std::optional<platform::PasteboardPicture> bytes;
    int looks = 0;
    platform::PasteboardContents look() override {
        ++looks;
        return contents;
    }
    Result<platform::PasteboardPicture> picture() override {
        if (!bytes) {
            return fail("unreadable");
        }
        return *bytes;
    }
};

ui::session::SessionInfoView opened(const fs::path& folder) {
    ui::session::SessionInfoView v;
    v.project.state = "open";
    v.project.file = (folder / "project.json").string();
    v.project.folder = folder.string();
    v.project.writable = true;
    v.revisions = {1, 1, 1, false};
    v.apiLevel = 3;
    return v;
}

struct Studio {
    fake::Rig claude;
    fs::path root = fs::temp_directory_path() / fmt::format("avgen-chat-input-{}", ::getpid());
    fs::path project = root / "First.avgen";
    app::Engine engine{app::EngineMode::Offline};
    app::JobSystem jobs{2};
    ai::ControlPlane plane{engine, &jobs};
    ui::studio::StudioStore store;
    ui::shell::CommandRegistry commands;
    ws::CreateWorkspace create{"run-1"};
    FakePasteboard board;
    std::string clipboard; // ImGui's, in this test only
    ws::AgentAccess access;
    std::function<ws::AgentAccess()> accessNow;
    int imports = 0;
    int saves = 0;
    std::function<void()> saveCopy;
    ImGuiContext* ctx = nullptr;
    bool logging = false;
    std::string seen;
    testui::Picture look;

    Studio() {
        fs::remove_all(root);
        fs::create_directories(project);
        root = fs::canonical(root);
        project = root / "First.avgen";
        ctx = ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(1280.0f, 900.0f);
        io.IniFilename = nullptr;
        io.ConfigMacOSXBehaviors = true; // Cmd is Cmd
        io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        ImGuiPlatformIO& platform = ImGui::GetPlatformIO();
        platform.Platform_ClipboardUserData = &clipboard;
        platform.Platform_SetClipboardTextFn = [](ImGuiContext*, const char* words) {
            *static_cast<std::string*>(ImGui::GetPlatformIO().Platform_ClipboardUserData) = words;
        };
        platform.Platform_GetClipboardTextFn = [](ImGuiContext*) {
            return static_cast<std::string*>(ImGui::GetPlatformIO().Platform_ClipboardUserData)->c_str();
        };
        REQUIRE(ui::kit::loadFonts());
        claude.apply(plane);
        plane.setRelay(AVGEN_ATTACH_HELPER, {"mcp", "--attach"});
        claude.script({fake::Turn{"Done."}, fake::Turn{"Done again."}});
        ui::shell::Command save;
        save.id = ui::shell::cmd::kSaveProjectAs;
        save.label = "Save Project As";
        save.category = "File";
        save.run = [this] {
            ++saves;
            if (saveCopy) {
                saveCopy();
            }
        };
        REQUIRE(commands.add(std::move(save)).has_value());
        create.plane = &plane;
        create.store = &store;
        create.commands = &commands;
        create.pasteboard = &board;
        create.agentAccess = [this] { return accessNow ? accessNow() : access; };
        create.importOutside = [this] { ++imports; };
        create.worldGeneration = [this] { return engine.projectGeneration(); };
        create.registerCommands();
        (void)store.applyInfo(opened(project));
        frames(6);
    }
    ~Studio() {
        plane.shutdown();
        look.close();
        ImGui::DestroyContext(ctx);
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    Studio(const Studio&) = delete;
    Studio& operator=(const Studio&) = delete;

    void frame() {
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        look.newFrame();
        ImGui::NewFrame();
        if (logging) {
            ImGui::LogToBuffer();
        }
        plane.pump();
        create.update();
        const ImGuiID dock = ImGui::DockSpaceOverViewport(0, nullptr, ImGuiDockNodeFlags_None);
        create.draw(dock, false);
        if (logging) {
            seen = ImGui::GetCurrentContext()->LogBuffer.c_str();
            ImGui::LogFinish();
        }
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
    bool shows(std::string_view part) {
        logging = true;
        frame();
        logging = false;
        return seen.find(part) != std::string::npos;
    }
    void press() {
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        frame();
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        frames(4);
    }
    // The pointer moved until an item called `label` is hovered. False: not drawn.
    bool over(const char* label) {
        const ImVec2 size = ImGui::GetIO().DisplaySize;
        for (float y = size.y - 4.0f; y > 0.0f; y -= 7.0f) {
            for (float x = 4.0f; x < size.x; x += 9.0f) {
                ImGui::GetIO().AddMousePosEvent(x, y);
                frame();
                const ImGuiContext& g = *ImGui::GetCurrentContext();
                if (g.HoveredId == 0) {
                    continue;
                }
                // A multi-line field is a window of its own, under its parent's id: any window's id of this name.
                for (ImGuiWindow* w : g.Windows) {
                    if (w->WasActive && g.HoveredId == w->GetID(label)) {
                        return true;
                    }
                }
            }
        }
        return false;
    }
    // False: not drawn, or disabled.
    bool click(const char* label) {
        if (!over(label) || ImGui::GetCurrentContext()->HoveredIdIsDisabled) {
            return false;
        }
        press();
        return true;
    }
    bool clickBox() { return click("##message"); }
    void key(ImGuiKey k) {
        ImGui::GetIO().AddKeyEvent(k, true);
        frame();
        ImGui::GetIO().AddKeyEvent(k, false);
        frames(2);
    }
    void command(ImGuiKey k, int held = 1) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddKeyEvent(ImGuiMod_Super, true);
        io.AddKeyEvent(ImGuiKey_LeftSuper, true);
        frame();
        io.AddKeyEvent(k, true);
        frames(held);
        io.AddKeyEvent(k, false);
        io.AddKeyEvent(ImGuiKey_LeftSuper, false);
        io.AddKeyEvent(ImGuiMod_Super, false);
        frames(3);
    }
    void type(const char* text) {
        ImGui::GetIO().AddInputCharactersUTF8(text);
        frames(3);
    }
    bool sent() {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(40);
        while (plane.currentTask() != nullptr && !plane.currentTask()->finished() && std::chrono::steady_clock::now() < end) {
            frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return plane.currentTask() != nullptr && plane.currentTask()->finished();
    }
    std::vector<std::uint8_t> picture() {
        const fs::path file = root / "source.png";
        const std::vector<std::uint8_t> rgba(64 * 48 * 4, 180);
        REQUIRE(assets::writePng(file, 64, 48, rgba).has_value());
        std::ifstream in(file, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    }
};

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
    const std::string close = fmt::format("{}##outside-dismiss", ui::kit::icon::kClose);
    REQUIRE(s.click(close.c_str()));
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
