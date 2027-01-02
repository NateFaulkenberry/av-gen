// ADR-3400: choosing Gemini and sending, and changing the assistant in Settings, by REAL ImGui mouse and keyboard input through the
// real Create workspace and the real Settings panel. Headless ImGui: no window, no GPU. agy and Claude Code are the stand-ins.

#include "ai/control_plane.hpp"
#include "app/claude_accounts.hpp"
#include "app/engine.hpp"
#include "app/gemini_account.hpp"
#include "app/job_system.hpp"
#include "app/settings.hpp"
#include "integration/fake_claude_rig.hpp"
#include "integration/gemini_rig.hpp"
#include "rendering/imgui_errors.hpp"
#include "rendering/ui_picture.hpp"
#include "ui/e2e/item_registry.hpp"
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
        testui::failOnImGuiErrors();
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
    CHECK(has(words, "Google account \xc2\xb7 "));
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
    auto& items = ui::e2e::ItemRegistry::get();
    items.enable(true);
    s.panel.show(ui::SettingsPanel::Section::Assistant);
    s.screen.body = [&] { s.drawSettings(); };
    s.screen.frames(4);
    // "Gemini" of Runs on, pressed where it is drawn.
    const auto press = [&] {
        ui::e2e::Query q;
        q.window = "settings-content";
        q.label = "Gemini";
        q.exact = true;
        const ui::e2e::Item* item = items.find(q);
        REQUIRE(item != nullptr);
        s.screen.move(item->centre());
        for (const bool down : {true, false}) {
            ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, down);
            s.screen.frame();
        }
        s.screen.frames(3);
    };
    CHECK_FALSE(has(s.screen.words(), "Google account")); // it is set up when it is chosen
    press();
    CHECK(s.plane.assistant() == ai::AssistantKind::Claude);
    s.plane.cancelCurrentTask();
    REQUIRE(s.until([&] { return s.plane.currentTask()->finished(); }));
    press();
    CHECK(s.plane.assistant() == ai::AssistantKind::Gemini);
    CHECK(s.chosen == ai::AssistantKind::Gemini);
    CHECK(has(s.screen.words(), "Antigravity CLI is not installed")); // a sentence, and nothing is started
    items.enable(false);
}
