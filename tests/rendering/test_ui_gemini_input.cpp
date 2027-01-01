// ADR-3400: choosing Gemini and sending, and the notices at the bottom of Settings, by REAL ImGui mouse and keyboard input through the
// real Create workspace and the real Settings panel. Headless ImGui: no window, no GPU. agy and Claude Code are the stand-ins.

#include "ai/control_plane.hpp"
#include "app/claude_accounts.hpp"
#include "app/engine.hpp"
#include "app/gemini_account.hpp"
#include "app/job_system.hpp"
#include "app/settings.hpp"
#include "integration/fake_claude_rig.hpp"
#include "integration/gemini_rig.hpp"
#include "rendering/ui_picture.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/settings_panel.hpp"
#include "ui/studio/store.hpp"
#include "ui/workspace/create_workspace.hpp"

#include <catch2/catch_test_macros.hpp>

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <thread>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;
namespace ws = avgen::ui::workspace;

namespace {

class Screen {
public:
    Screen() {
        ctx_ = ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(1280.0f, 900.0f);
        io.IniFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        REQUIRE(ui::kit::loadFonts());
    }
    ~Screen() {
        look.close();
        ImGui::DestroyContext(ctx_);
    }
    Screen(const Screen&) = delete;
    Screen& operator=(const Screen&) = delete;
    std::function<void()> body;
    testui::Picture look;

    void frame() {
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        look.newFrame();
        ImGui::NewFrame();
        if (logging_) {
            ImGui::LogToBuffer();
        }
        body();
        if (logging_) {
            words_ = ImGui::GetCurrentContext()->LogBuffer.c_str();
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
    std::string words() {
        logging_ = true;
        frame();
        logging_ = false;
        return words_;
    }
    void move(ImVec2 p) {
        ImGui::GetIO().AddMousePosEvent(p.x, p.y);
        frame();
    }
    // A press and release on the item called `label` of the window whose name holds `window`, found by moving the pointer.
    // False: no such item is drawn, or it is disabled.
    bool click(const char* window, const char* label) {
        for (int pass = 0; pass < 2; ++pass) {
            ImGuiWindow* w = nullptr;
            for (ImGuiWindow* each : ImGui::GetCurrentContext()->Windows) {
                if (each->WasActive && std::strstr(each->Name, window) != nullptr) {
                    w = each;
                }
            }
            if (w == nullptr) {
                return false;
            }
            const ImGuiID id = w->GetID(label);
            const ImRect area = w->InnerRect;
            for (float y = area.Min.y + 2.0f; y < area.Max.y; y += 6.0f) {
                for (float x = area.Min.x + 6.0f; x < area.Max.x; x += 14.0f) {
                    move(ImVec2(x, y));
                    if (ImGui::GetCurrentContext()->HoveredId != id) {
                        continue;
                    }
                    if ((ImGui::GetCurrentContext()->HoveredIdIsDisabled)) {
                        return false;
                    }
                    ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, true);
                    frame();
                    ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, false);
                    frame();
                    frames(3);
                    return true;
                }
            }
            // Further down: the wheel, to the end.
            for (int i = 0; i < 60; ++i) {
                ImGui::GetIO().AddMouseWheelEvent(0.0f, -5.0f);
                frame();
            }
        }
        return false;
    }
    void key(ImGuiKey k) {
        ImGui::GetIO().AddKeyEvent(k, true);
        frame();
        ImGui::GetIO().AddKeyEvent(k, false);
        frame();
    }
    void type(const char* text) {
        ImGui::GetIO().AddInputCharactersUTF8(text);
        frames(2);
    }

private:
    ImGuiContext* ctx_ = nullptr;
    bool logging_ = false;
    std::string words_;
};

bool has(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }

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

// Studio's wiring of the two assistants (Application's, over the stand-ins).
struct Studio {
    gemini::Rig gem;
    fake::Rig claude;
    app::Engine engine{app::EngineMode::Offline};
    app::JobSystem jobs{2};
    ai::ControlPlane plane{engine, &jobs};
    ui::studio::StudioStore store;
    ui::shell::CommandRegistry commands;
    ws::CreateWorkspace create{"run-1"};
    app::AppSettings settings;
    app::gemini::GeminiAccount account;
    ui::SettingsPanel panel;
    std::optional<app::claude::ClaudeAccounts> accounts; // for the Claude page: no PATH, so no real claude is found
    std::optional<ai::AssistantKind> chosen = ai::AssistantKind::Claude;
    bool claudeToo = true;
    Screen screen;

    explicit Studio(const std::string& name) : gem(name), account(gem.root / "g", settings.gemini, "", gem.home, {}, gemini::kFakeSigned) {
        claude.apply(plane);
        plane.setRelay(AVGEN_ATTACH_HELPER, {"mcp", "--attach"});
        plane.setReadableFolders({gem.shelf.string()}, gem.access());
        apply();
        create.plane = &plane;
        create.store = &store;
        create.commands = &commands;
        create.assistantFacts = [this] { return ws::AssistantFacts{!chosen, {}, false, claudeToo}; };
        create.chooseAssistant = [this](ai::AssistantKind k) { return choose(k); };
        create.registerCommands();
        accounts.emplace(gem.root / "claude-prefs", settings.claude, std::vector<std::string>{}, gem.home);
        panel.claude = &*accounts;
        panel.settings = &settings;
        panel.gemini = &account;
        panel.assistantInUse = [this] { return chosen; };
        panel.assistantBusy = [this] { return plane.currentTask() != nullptr && !plane.currentTask()->finished(); };
        panel.chooseAssistant = [this](ai::AssistantKind k) { return choose(k); };
        panel.onChanged = [this] { apply(); };
        (void)store.applyInfo(opened(gem.project));
        screen.body = [this] { drawCreate(); };
        screen.frames(6);
    }
    ~Studio() { plane.shutdown(); }
    void apply() {
        ai::GeminiSetup s;
        s.executable = AVGEN_FAKE_AGY;
        s.signer = gemini::kFakeSigned;
        s.home = gem.home;
        s.effort = "low";
        s.usageDir = gem.root / "usage";
        s.extraEnvironment = {{"AVGEN_FAKE_AGY_SCRIPT", gem.scriptFile().string()}, {"AVGEN_FAKE_AGY_LOG", gem.logFile().string()}};
        plane.setGemini(s);
    }
    std::string choose(ai::AssistantKind k) {
        if (!plane.setAssistant(k)) {
            return "busy";
        }
        chosen = k;
        return {};
    }
    void drawCreate() {
        plane.pump();
        create.update();
        const ImGuiID dock = ImGui::DockSpaceOverViewport(0, nullptr, ImGuiDockNodeFlags_None);
        create.draw(dock, false);
    }
    void drawSettings() {
        plane.pump();
        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
        ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
        ImGui::Begin("Settings", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove);
        panel.draw(engine);
        ImGui::End();
    }
    bool until(const std::function<bool()>& what) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(40);
        while (!what() && std::chrono::steady_clock::now() < end) {
            screen.frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return what();
    }
    // Clicks in the message box, types and presses Enter.
    void send(const char* words) {
        create.setDraft("");
        screen.frames(3);
        screen.type(words);
        screen.key(ImGuiKey_Enter);
        screen.frames(3);
    }
};

json say(std::string text) { return {{"mcp", true}, {"ids", true}, {"turns", json::array({{{"text", std::move(text)}, {"tools", json::array()}}})}}; }

} // namespace

TEST_CASE("Create: choosing Gemini and the first message, by hand, with nothing to agree to", "[ui][gemini][gemini-ui][real-input]") {
    Studio s("ui_first");
    s.gem.script(say("Hello from the stand-in."));
    s.chosen.reset();
    s.screen.frames(4);
    CHECK(has(s.screen.words(), "Which assistant do you want to use?"));
    s.send("hello"); // there is nothing to type into yet
    CHECK(s.plane.currentTask() == nullptr);

    REQUIRE(s.screen.click("assistant-step", "Use Gemini"));
    CHECK(s.plane.assistant() == ai::AssistantKind::Gemini);
    CHECK(s.gem.records("conversation").empty()); // choosing sends nothing
    std::string words = s.screen.words();
    CHECK_FALSE(has(words, "What Gemini can see and do"));
    CHECK_FALSE(has(words, "agree"));
    s.send("hello");
    REQUIRE(s.plane.currentTask() != nullptr);
    REQUIRE(s.until([&] { return s.plane.currentTask()->finished(); }));
    INFO(s.plane.currentTask()->outcome().error);
    CHECK(s.plane.currentTask()->outcome().success);
    REQUIRE(s.gem.records("user").size() == 1);
    CHECK(has(s.gem.records("user")[0].value("text", ""), "hello"));
    s.screen.frames(4);
    CHECK(s.create.model().log().messages().back().text == "Hello from the stand-in.");
    words = s.screen.words();
    CHECK(has(words, "Runs Antigravity CLI on your Google account"));
    CHECK_FALSE(has(words, "Claude"));
}

TEST_CASE("Create: a project Claude worked on goes on with Gemini without a question, by hand", "[ui][gemini][gemini-ui][real-input]") {
    Studio s("ui_project");
    s.claude.script({fake::Turn{"Blue."}});
    s.gem.script(say("Wide."));
    s.send("paint it blue");
    REQUIRE(s.plane.currentTask() != nullptr);
    REQUIRE(s.until([&] { return s.plane.currentTask()->finished(); }));
    CHECK(s.gem.records("conversation").empty());
    CHECK(s.choose(ai::AssistantKind::Gemini).empty());
    s.screen.frames(4);
    CHECK_FALSE(has(s.screen.words(), "will now go to Google"));
    const auto before = s.plane.currentTask();
    s.send("make it wide");
    REQUIRE(s.plane.currentTask() != before);
    REQUIRE(s.until([&] { return s.plane.currentTask()->finished(); }));
    REQUIRE(s.gem.records("user").size() == 1);
    CHECK(has(s.gem.records("user")[0].value("text", ""), "paint it blue"));
}

TEST_CASE("Settings: the assistant is chosen by hand, not while a request runs", "[ui][gemini][gemini-ui][real-input]") {
    Studio s("ui_settings");
    s.claude.script({fake::Turn{"Done.", {}, "", json{{"waitMs", 60000}}}});
    s.send("take your time");
    REQUIRE(s.plane.currentTask() != nullptr);
    s.panel.show(ui::SettingsPanel::Section::Gemini);
    s.screen.body = [&] { s.drawSettings(); };
    s.screen.frames(4);
    CHECK(has(s.screen.words(), "Antigravity CLI is not installed")); // a sentence, and nothing is started
    CHECK_FALSE(s.screen.click("settings-content", "Use Gemini"));
    CHECK(s.plane.assistant() == ai::AssistantKind::Claude);
    s.plane.cancelCurrentTask();
    REQUIRE(s.until([&] { return s.plane.currentTask()->finished(); }));
    REQUIRE(s.screen.click("settings-content", "Use Gemini"));
    CHECK(s.plane.assistant() == ai::AssistantKind::Gemini);
    CHECK(s.chosen == ai::AssistantKind::Gemini);


    // The notice is for reading: nothing to tick, nothing held back.
    const std::string words = s.screen.words();
    CHECK(has(words, "What goes to Google"));
    CHECK_FALSE(has(words, "I have read this"));
    CHECK(words.find("Readable folders") < words.find("What goes to Google"));
}

TEST_CASE("Settings: the Claude page ends with what goes to Anthropic and what Claude can do", "[ui][gemini][gemini-ui][real-input][claude-notice]") {
    Studio s("ui_claude_page");
    s.panel.show(ui::SettingsPanel::Section::Claude);
    s.screen.body = [&] { s.drawSettings(); };
    ImGui::GetIO().DisplaySize = ImVec2(1280.0f, 6000.0f); // the whole page at once: only what is drawn is read
    s.screen.frames(4);
    const std::string words = s.screen.words();
    INFO(words);
    const std::size_t folders = words.find("Readable folders");
    const std::size_t sent = words.find("What goes to Anthropic");
    const std::size_t can = words.find("What Claude can see and do inside AV Gen");
    REQUIRE(folders != std::string::npos);
    REQUIRE(sent != std::string::npos);
    REQUIRE(can != std::string::npos);
    CHECK(folders < sent);
    CHECK(sent < can);
    CHECK(has(words, "Privacy settings"));
    CHECK(has(words, "Anthropic's terms"));
    CHECK(has(words, "Terms for organizations"));
    CHECK_FALSE(has(words, "agree"));
    CHECK(s.gem.records("conversation").empty());
}

// ADR-3449: the list of what the assistants may read is complete, and each thing is changed in one place.
TEST_CASE("Settings: the material library stands under Readable folders, and follows the field it is set in",
          "[ui][gemini-ui][real-input][readable-library]") {
    using Section = ui::SettingsPanel::Section;
    Studio s("ui_library");
    s.screen.body = [&] { s.drawSettings(); };
    ImGui::GetIO().DisplaySize = ImVec2(1280.0f, 6000.0f);
    s.settings.claude.readableFolders.clear();
    std::string chosen;
    s.panel.pickFolder = [&](std::function<void(std::string)> done) { done(chosen); };
    // The list as a person reads it: the words from its heading to the next one.
    const auto list = [&](Section page) {
        s.panel.show(page);
        s.screen.frames(4);
        const std::string words = s.screen.words();
        const std::size_t from = words.find("Readable folders");
        REQUIRE(from != std::string::npos);
        return words.substr(from, words.find("What goes to", from) - from);
    };
    const auto field = [&](const std::string& path) { // typed over what is there
        s.panel.show(Section::Claude);
        s.screen.frames(4);
        REQUIRE(s.screen.click("settings-content", "##material-library"));
        ImGui::GetIO().AddKeyEvent(ImGuiMod_Super, true);
        s.screen.key(ImGuiKey_A);
        ImGui::GetIO().AddKeyEvent(ImGuiMod_Super, false);
        s.screen.key(ImGuiKey_Backspace);
        if (!path.empty()) {
            s.screen.type(path.c_str());
        }
        s.screen.key(ImGuiKey_Enter);
        s.screen.frames(3);
        REQUIRE(s.settings.claude.agents.materialLibrary == path);
    };
    for (const Section page : {Section::Claude, Section::Gemini}) {
        CHECK_FALSE(has(list(page), "Material library")); // none is set
    }
    field("/Volumes/Work/Surfaces");
    for (const Section page : {Section::Claude, Section::Gemini}) {
        const std::string now = list(page);
        INFO(now);
        CHECK(has(now, "/Volumes/Work/Surfaces"));
        CHECK(has(now, "Material library"));
        CHECK_FALSE(has(now, "Remove")); // it is changed where it is set
    }
    chosen = "/Volumes/Work/Stone";
    s.panel.show(Section::Claude);
    s.screen.frames(4);
    REQUIRE(s.screen.click("settings-content", "Choose...##material-library"));
    CHECK(has(list(Section::Claude), "/Volumes/Work/Stone"));
    CHECK_FALSE(has(list(Section::Claude), "Surfaces"));
    field("");
    CHECK_FALSE(has(list(Section::Claude), "Material library"));
    CHECK_FALSE(has(list(Section::Gemini), "Stone"));
}

// `[.settings-notices-look]` (hidden): the bottom of both assistants' pages, at Settings' usual size and narrow, both themes.
// AVGEN_LOOK_DIR=<folder> avgen_render_tests '[settings-notices-look]'.
TEST_CASE("Settings: pictures of the notices", "[.settings-notices-look]") {
    const char* out = std::getenv("AVGEN_LOOK_DIR");
    REQUIRE(out != nullptr);
    using Section = ui::SettingsPanel::Section;
    for (const bool light : {false, true}) {
        for (const auto& [name, width] : {std::pair{"usual", 640.0f}, std::pair{"narrow", 440.0f}}) {
            for (const auto& [page, section] : {std::pair{"claude", Section::Claude}, std::pair{"gemini", Section::Gemini}}) {
                Studio s("look_settings");
                s.panel.show(section);
                ImGui::GetIO().DisplaySize = ImVec2(width, 560.0f);
                s.screen.body = [&] { s.drawSettings(); };
                s.screen.look.open(light);
                s.screen.frames(6);
                ImGui::GetIO().AddMousePosEvent(width * 0.7f, 280.0f);
                for (int i = 0; i < 80; ++i) {
                    ImGui::GetIO().AddMouseWheelEvent(0.0f, -5.0f);
                    s.screen.frame();
                }
                s.screen.frames(6);
                const auto file = [&](const char* part) {
                    return fs::path(out) / fmt::format("settings-{}-{}-{}-{}.png", page, name, light ? "light" : "dark", part);
                };
                s.screen.look.save(file("bottom"));
                for (int i = 0; i < 5; ++i) {
                    ImGui::GetIO().AddMouseWheelEvent(0.0f, 4.0f);
                    s.screen.frame();
                }
                s.screen.frames(6);
                s.screen.look.save(file("above"));
            }
        }
    }
}
