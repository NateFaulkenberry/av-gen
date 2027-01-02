// Settings (its eight pages, the search, the narrow window) by real mouse and keyboard, every control writing what it says.
// Headless ImGui: no window, no device; Claude Code is the stand-in of tests/support/fake-claude, and nothing is installed.
// The hidden `[.settings-look]` case draws every page: AVGEN_LOOK_DIR=<folder> avgen_render_tests '[.settings-look]'.

#include "app/claude_accounts.hpp"
#include "app/engine.hpp"
#include "app/gemini_account.hpp"
#include "app/settings.hpp"
#include "rendering/ui_page.hpp"
#include "ui/kit/page.hpp"
#include "ui/settings_panel.hpp"

#include <catch2/catch_test_macros.hpp>

#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <unistd.h>

using namespace avgen;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
using Section = ui::SettingsPanel::Section;

namespace {

struct Settings {
    fs::path root;
    app::AppSettings app;
    float pictureSize = 1.0f;
    int saved = 0;
    int checkedForUpdates = 0;
    bool closed = false;
    bool busy = false;
    std::string link;
    std::string shown;
    std::string picked; // what the folder picker answers
    std::optional<ai::AssistantKind> uses = ai::AssistantKind::Claude;
    std::optional<app::claude::ClaudeAccounts> accounts;
    std::optional<app::gemini::GeminiAccount> google;
    std::optional<app::Engine> engine;
    ui::SettingsPanel panel;
    testui::Page page;

    explicit Settings(const std::string& name, ImVec2 size = ImVec2(880.0f, 620.0f)) : page(size) {
        root = fs::temp_directory_path() / ("avgen-settings-" + name + "-" + std::to_string(::getpid()));
        fs::remove_all(root);
        fs::create_directories(root / "home" / "Documents");
        fs::create_directories(root / "prefs");
        engine.emplace(app::EngineMode::Offline);
        const fs::path fake = fs::path(AVGEN_SOURCE_DIR) / "tests" / "support" / "fake-claude";
        accounts.emplace(root / "prefs", app.claude, std::vector<std::string>{"PATH=" + fake.string() + ":/usr/bin:/bin", "HOME=" + (root / "home").string()},
                         root / "home");
        accounts->refresh();
        google.emplace(root / "g", app.gemini, "", root / "home");
        panel.claude = &*accounts;
        panel.gemini = &*google;
        panel.settings = &app;
        panel.canvasRenderScale = &pictureSize;
        panel.version = "0.9.31";
        panel.settingsFile = (root / "prefs" / "settings.json").string();
        panel.assistantInUse = [this] { return uses; };
        panel.assistantBusy = [this] { return busy; };
        panel.chooseAssistant = [this](ai::AssistantKind k) {
            uses = k;
            return std::string{};
        };
        panel.onChanged = [this] { ++saved; };
        panel.updateStatus = [] { return std::string("Checked less than an hour ago."); };
        panel.updatesPossible = [] { return true; };
        panel.onAutomaticUpdates = [this](bool on) { app.studio.updates.automatic = on; };
        panel.onCheckForUpdates = [this] { ++checkedForUpdates; };
        panel.liveNow = [] { return std::string("High, 60 fps"); };
        panel.openUrl = [this](const std::string& url) { link = url; };
        panel.showInFinder = [this](const std::string& file) { shown = file; };
        panel.pickFolder = [this](std::function<void(std::string)> done) { done(picked); };
        panel.readableFolderProblem = [](const std::string& entry) {
            return entry.find("References") != std::string::npos ? std::string("~/Pictures/References is not there.")
                   : entry.find("/.ssh") != std::string::npos    ? std::string("AV Gen may never read that folder.")
                                                                 : std::string{};
        };
        panel.materialLibraryCount = [](const std::string& folder) { return folder.find("No Such") != std::string::npos ? -1 : 214; };
        panel.artAppNotes = [] {
            return std::vector<ui::SettingsPanel::ArtAppNote>{{"blender", "Blender", true, true, ""},
                                                              {"designer", "Substance 3D Designer", true, true, ""},
                                                              {"painter", "Substance 3D Painter", false, false, "it is not installed"}};
        };
        page.body = [this] {
            accounts->poll();
            panel.poll();
            ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
            ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
            ImGui::PushStyleColor(ImGuiCol_WindowBg, ui::palette().panel);
            ImGui::Begin("Settings", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove);
            ImGui::PopStyleColor();
            ImGui::PopStyleVar();
            closed = ui::kit::windowHeader("Settings") || closed;
            panel.draw(*engine);
            ImGui::End();
        };
        page.frames(4);
    }
    ~Settings() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    void go(Section s) {
        panel.show(s);
        page.frames(4);
    }
    // Presses it, and how many times that saved.
    int press(const std::string& label, int index = 0) {
        const int before = saved;
        page.click(label, index);
        return saved - before;
    }
    // The same for a choice whose whole name this is ("2" is in many names).
    int pick(const std::string& whole) {
        const int before = saved;
        const auto& items = ui::e2e::ItemRegistry::get().items();
        const auto it = std::find_if(items.begin(), items.end(), [&](const auto& item) { return item.label == whole; });
        REQUIRE(it != items.end());
        page.click(it->centre());
        return saved - before;
    }
    void over(const std::string& field, const std::string& words) { // typed over what is there
        page.click(field);
        ImGui::GetIO().AddKeyEvent(ImGuiMod_Super, true);
        page.key(ImGuiKey_A);
        ImGui::GetIO().AddKeyEvent(ImGuiMod_Super, false);
        page.key(ImGuiKey_Backspace);
        if (!words.empty()) {
            page.type(words.c_str());
        }
        page.key(ImGuiKey_Enter);
        page.frames(2);
    }
    void find(const std::string& words) { over("##find-setting", words); }
    bool there(const std::string& label) { return page.find(label) != nullptr; }
    bool dead(const std::string& label) {
        const auto* item = page.find(label);
        REQUIRE(item != nullptr);
        return item->disabled;
    }
    void settle() {
        REQUIRE(accounts->waitIdle(10s));
        page.frames(4);
    }
};

} // namespace

TEST_CASE("Settings: General's controls write what they say", "[ui][settings-window][real-input]") {
    Settings s("general");
    std::optional<app::AppearanceTheme> theme;
    s.panel.onAppearanceChanged = [&](app::AppearanceTheme t) { theme = t; };
    CHECK(s.press("Light") == 1);
    CHECK(s.app.appearance == app::AppearanceTheme::Light);
    CHECK(theme == app::AppearanceTheme::Light);
    CHECK(s.press("Light") == 0); // it is chosen already
    CHECK(s.press("Compact") == 1);
    CHECK(s.app.timelineDensity == "compact");
    const bool autosave = s.app.studio.autosave;
    CHECK(s.press("##save-automatically") == 1);
    CHECK(s.app.studio.autosave != autosave);
    s.app.studio.autosaveMinutes = 5;
    const auto* minutes = s.page.find("##autosave-minutes");
    REQUIRE(minutes != nullptr);
    const ImVec2 at = minutes->centre();
    s.page.move(at);
    s.page.mouse(true);
    s.page.move(ImVec2(at.x + 120.0f, at.y));
    s.page.mouse(false);
    CHECK(s.app.studio.autosaveMinutes > 5);
    const bool updates = s.app.studio.updates.automatic;
    s.page.click("##update-automatically");
    CHECK(s.app.studio.updates.automatic != updates);
    s.page.click("Check now");
    CHECK(s.checkedForUpdates == 1);
    CHECK(s.page.shows("0.9.31"));
    CHECK(s.page.shows("Checked less than an hour ago."));
    s.panel.updatesPossible = [] { return false; };
    s.page.frames(2);
    CHECK(s.dead("Check now"));
    CHECK(s.dead("##update-automatically"));
    s.page.click("Close");
    CHECK(s.closed);
}

TEST_CASE("Settings: the assistant, its accounts and Claude Code", "[ui][settings-window][real-input]") {
    Settings s("assistant");
    s.page.click("Assistant");
    bool manual = false;
    s.panel.onManualOnlyChanged = [&](bool on) { manual = on; };
    CHECK(s.press("##use-agents") == 1);
    CHECK(s.app.studio.manualOnly);
    CHECK(manual);
    CHECK(s.press("##use-agents") == 1);
    CHECK_FALSE(s.app.studio.manualOnly);
    s.settle();
    CHECK(s.page.shows("2.1.330"));
    CHECK(s.page.shows("No accounts yet."));

    for (const char* name : {"Studio", "Second"}) {
        s.page.click("##claude-add");
        s.page.type(name);
        s.page.click("Add and sign in");
        s.settle();
    }
    REQUIRE(s.app.claude.accounts.size() == 2);
    CHECK(s.page.shows("person@example.com"));
    CHECK(s.app.claude.activeAccount == s.app.claude.accounts[0].id);
    CHECK(s.press("##active", 1) == 1);
    CHECK(s.app.claude.activeAccount == s.app.claude.accounts[1].id);
    s.page.click("Sign out", 1);
    s.settle();
    CHECK(s.accounts->status(s.app.claude.accounts[1].id).state == app::claude::AccountState::SignedOut);
    CHECK(s.accounts->status(s.app.claude.accounts[0].id).state == app::claude::AccountState::SignedIn);

    s.page.click("Rename", 1);
    s.over("##rename", "Third");
    CHECK(s.app.claude.accounts[1].label == "Third");
    s.page.click("Remove", 1);
    CHECK(s.app.claude.accounts.size() == 2); // it asks first
    s.page.click("Keep it");
    CHECK_FALSE(s.there("Sign out and remove"));
    s.page.click("Remove", 1);
    s.page.click("Sign out and remove");
    s.settle();
    REQUIRE(s.app.claude.accounts.size() == 1);
    CHECK(s.app.claude.accounts[0].label == "Studio");

    s.over("##claude-path", "/nowhere/claude");
    CHECK(s.app.claude.executable == "/nowhere/claude");
    s.page.frames(4);
    CHECK(s.page.shows("Not installed"));
    s.page.click("Open the install guide");
    CHECK(s.link == app::claude::kInstallDocsUrl);

    s.busy = true;
    s.page.frames(2);
    CHECK(s.dead("Gemini"));
    s.busy = false;
    s.page.frames(2);
    s.page.click("Gemini");
    CHECK(s.uses == ai::AssistantKind::Gemini);
    CHECK_FALSE(s.page.shows("Claude Code"));
    CHECK(s.page.shows("Google account"));
    CHECK(s.dead("Sign in..."));
    s.over("##gemini-path", "agy");
    CHECK(s.app.gemini.executable.empty());
    CHECK(s.page.shows("A path must start with /"));
}

TEST_CASE("Settings: who works for you, for either assistant", "[ui][settings-window][real-input]") {
    Settings s("agents");
    s.page.click("Agents");
    const auto pick = [&](const char* combo, int row, const char* choice) {
        s.page.click(combo, row);
        const int before = s.saved;
        s.page.click(choice);
        CHECK(s.saved == before + 1);
    };
    pick("##model", 0, "Fable");
    CHECK(s.app.claude.model == "fable");
    pick("##effort", 2, "Extra high");
    CHECK(s.app.claude.agents.art.effort == "xhigh");
    CHECK(s.press("Reviewer") == 1);
    CHECK_FALSE(s.app.claude.agents.reviewer.enabled);
    const auto* off = s.page.find("##model", 3);
    REQUIRE(off != nullptr);
    CHECK(off->disabled);
    CHECK(s.pick("2") == 1);
    CHECK(s.app.claude.agents.atOnce == 2);

    s.uses = ai::AssistantKind::Gemini;
    s.page.frames(3);
    CHECK(s.page.shows("Same as orchestrator"));
    CHECK(s.press("Engine agent") == 1);
    CHECK_FALSE(s.app.gemini.engine.enabled);
    CHECK(s.app.claude.agents.engine.enabled); // the other's own
    CHECK(s.pick("1") == 1);
    CHECK(s.app.gemini.atOnce == 1);
}

TEST_CASE("Settings: folders are added, refused and taken away; the material library stands with them", "[ui][settings-window][real-input][readable-library]") {
    Settings s("folders");
    s.app.claude.readableFolders = {"~/Documents/AV Gen", "~/Pictures/References"};
    s.page.click("Folders and files");
    CHECK(s.page.shows("The open project"));
    CHECK(s.page.shows("Not found"));
    CHECK_FALSE(s.page.shows("Material library"));
    s.picked = "/Volumes/Work/Stems/";
    CHECK(s.press("Add a folder...") == 1);
    CHECK(s.app.claude.readableFolders.back() == "/Volumes/Work/Stems");
    CHECK(s.press("Add a folder...") == 0); // it is there
    s.picked = "/Volumes/Work/.ssh/keys";
    CHECK(s.press("Add a folder...") == 0);
    CHECK(s.page.shows("AV Gen may never read that folder."));
    CHECK(s.press("Remove", 1) == 1);
    CHECK(s.app.claude.readableFolders == std::vector<std::string>{"~/Documents/AV Gen", "/Volumes/Work/Stems"});
    CHECK_FALSE(s.page.shows("may never read"));

    s.picked = "/Volumes/Work/Videos";
    CHECK(s.press("Choose...") == 1);
    CHECK(s.app.studio.videosFolder == "/Volumes/Work/Videos");
    CHECK(s.press("Keep in the project") == 1);
    CHECK(s.app.studio.videosFolder.empty());
    CHECK(s.page.shows("Inside the project"));

    const auto slide = [&](float along) {
        const auto* line = s.page.find("##cleanup-keep");
        REQUIRE(line != nullptr);
        s.page.click(ImVec2(line->rect.x0 + (line->rect.x1 - line->rect.x0) * along, (line->rect.y0 + line->rect.y1) * 0.5f));
    };
    s.app.studio.cleanup = true;
    s.panel.cleanupPaused = "Clean-up is paused for this project.";
    s.page.frames(3);
    slide(0.97f);
    CHECK(s.app.studio.cleanupKeep == app::cleanup::Level::More);
    slide(0.03f);
    CHECK(s.app.studio.cleanupKeep == app::cleanup::Level::Least);
    slide(0.5f);
    CHECK(s.app.studio.cleanupKeep == app::cleanup::Level::Balanced);
    CHECK(s.page.shows("Clean-up is paused"));
    CHECK(s.press("##clean-up") == 1);
    CHECK_FALSE(s.app.studio.cleanup);
    slide(0.97f);
    CHECK(s.app.studio.cleanupKeep == app::cleanup::Level::Balanced);

    // Set, changed and cleared in Art programs; listed here with no cross of its own.
    s.go(Section::ArtPrograms);
    s.over("##material-library", "/Volumes/Work/Surfaces");
    CHECK(s.app.claude.agents.materialLibrary == "/Volumes/Work/Surfaces");
    CHECK(s.page.shows("214 materials"));
    for (const ai::AssistantKind k : {ai::AssistantKind::Claude, ai::AssistantKind::Gemini}) {
        s.uses = k;
        s.go(Section::Folders);
        CHECK(s.page.shows("/Volumes/Work/Surfaces"));
        CHECK(s.page.shows("Material library"));
        CHECK(s.page.find("Remove", 1) != nullptr);
        CHECK(s.page.find("Remove", 2) == nullptr); // one for each folder of the list
    }
}

TEST_CASE("Settings: the live picture and the art programs", "[ui][settings-window][real-input]") {
    Settings s("live");
    s.page.click("Live picture");
    CHECK(s.page.shows("High, 60 fps"));
    const auto middle = [&](const char* id) {
        const auto* item = s.page.find(id);
        REQUIRE(item != nullptr);
        return (item->rect.y0 + item->rect.y1) * 0.5f;
    };
    CHECK(middle("##live-target") - middle("##live-quality") == 32.0f); // as far apart as in the drawing
    CHECK(middle("##adaptive-canvas-floor") - middle("##live-target") == 32.0f);
    CHECK(middle("##live-antialias") - middle("##adaptive-canvas-floor") == 32.0f);
    s.page.click("##live-target");
    CHECK(s.press("30 fps") == 1);
    CHECK(s.app.liveTargetFps == 30);
    s.page.click("##adaptive-canvas-floor");
    CHECK(s.press("0.71x") == 1);
    CHECK(s.app.adaptiveCanvasFloor == 0.71f);
    s.page.click("##live-quality");
    CHECK(s.press("Medium") == 1);
    CHECK(s.app.liveQualityPinned == app::LiveQualityLevel::Medium);
    CHECK(s.dead("##adaptive-canvas-floor")); // only Auto moves
    CHECK(s.press("##live-antialias") == 1);
    CHECK_FALSE(s.app.liveAntialias);
    CHECK(s.press("##suspend-viewport-during-render") == 1);
    CHECK_FALSE(s.app.suspendViewportDuringRender);
    CHECK(s.press("##projection-logo") == 1); // ADR-3459
    CHECK_FALSE(s.app.projection.showLogo);
    const auto* line = s.page.find("##canvas-render-scale");
    REQUIRE(line != nullptr);
    s.page.click(ImVec2(line->rect.x0 + 3.0f, (line->rect.y0 + line->rect.y1) * 0.5f));
    CHECK(s.pictureSize < 0.3f);
    CHECK(s.app.canvasRenderScale == s.pictureSize);

    s.page.click("Art programs");
    CHECK(s.page.shows("Found"));
    CHECK(s.page.shows("Not found"));                          // Painter
    CHECK_FALSE(s.page.shows("The art agent has no"));          // an optional one that is not there is no fault
    for (const auto& [field, saved] : {std::pair<const char*, std::string*>{"##blender-path", &s.app.claude.agents.blender},
                                       {"##blender-mcp-path", &s.app.claude.agents.blenderMcp},
                                       {"##designer-path", &s.app.claude.agents.designer},
                                       {"##painter-path", &s.app.claude.agents.painter}}) {
        INFO(field);
        s.over(field, "/Apps/it");
        CHECK(*saved == "/Apps/it");
        s.over(field, "it");
        CHECK(*saved == "/Apps/it"); // no full path: refused
        CHECK(s.page.shows("A path must start with /"));
        s.over(field, "");
        CHECK(saved->empty());
    }
    s.over("##material-library", "/Volumes/No Such");
    CHECK(s.page.shows("Folder not found"));
    s.picked = "/Volumes/Work/Stone";
    CHECK(s.press("Choose...") == 1);
    CHECK(s.app.claude.agents.materialLibrary == "/Volumes/Work/Stone");
    s.panel.artAppNotes = [] {
        return std::vector<ui::SettingsPanel::ArtAppNote>{{"blender", "Blender", true, false, "blender-mcp was not found"}, {"houdini", "Houdini", true, true, ""}};
    };
    s.page.frames(3);
    CHECK(s.page.shows("The art agent has no Blender tools: blender-mcp was not found"));
    CHECK(s.page.shows("Houdini"));
}

TEST_CASE("Settings: filmed takes ask for a yes, and the notices are all in Privacy", "[ui][settings-window][real-input][claude-notice]") {
    Settings s("film");
    s.page.click("Filmed takes");
    CHECK(s.page.shows("Not set up"));
    CHECK(s.dead("Install"));
    CHECK(s.dead("Use one I have"));
    CHECK(s.dead("Stop"));
    s.picked = (s.root / "GEM-X").string();
    s.page.click("Choose...");
    CHECK(s.dead("Install")); // not agreed to
    s.page.click("I have read the licenses and agree to them");
    CHECK_FALSE(s.dead("Install"));
    CHECK_FALSE(s.dead("Use one I have"));
    CHECK(s.saved == 0); // a tick alone sets nothing up
    for (const auto& [name, where] : {std::pair{"SAM", "sam-3d-body"}, std::pair{"NVIDIA Open Model", "nvidia-open-model-license"}, std::pair{"Apache 2.0", "GEM-X"}}) {
        s.page.click(name);
        CHECK(s.link.find(where) != std::string::npos);
    }
    s.app.claude.agents.filmReaderAgreed = true;
    s.page.click("I have read the licenses and agree to them"); // taken back
    CHECK_FALSE(s.app.claude.agents.filmReaderAgreed);
    CHECK(s.saved == 1);
    s.page.click("Asks");
    CHECK(s.page.shows("SAM License"));

    ImGui::GetIO().DisplaySize = ImVec2(880.0f, 2400.0f); // the whole page at once
    s.go(Section::Privacy);
    for (const char* words : {"What goes to Anthropic", "Leaves your Mac", "What the assistant can do on this Mac", "What goes to Google", "Gemini is not in use",
                              "Where things are kept", "Claude sign-ins", "Google sign-in"}) {
        INFO(words);
        CHECK(s.page.shows(words));
    }
    CHECK_FALSE(s.page.shows("agree"));
    CHECK(s.page.text.find("What goes to Anthropic") < s.page.text.find("What the assistant can do on this Mac"));
    for (const auto& [name, where] : {std::pair{"Privacy settings", "data-privacy-controls"}, std::pair{"Anthropic's terms", "consumer-terms"},
                                      std::pair{"Terms for organizations", "commercial-terms"}}) {
        s.page.click(name);
        CHECK(s.link.find(where) != std::string::npos);
    }
    s.page.click("Abilities");
    CHECK(s.page.shows("It has no general file editing and no Terminal."));
    s.page.click("Google");
    CHECK(s.page.shows("Enable Telemetry"));
    s.page.click("Google's terms");
    CHECK(s.link == app::gemini::kTermsUrl);
    s.page.click("Show in Finder");
    CHECK(s.shown == s.panel.settingsFile);

    s.uses = ai::AssistantKind::Gemini;
    s.go(Section::Privacy);
    CHECK(s.page.text.find("What goes to Google") < s.page.text.find("What goes to Anthropic"));
}

// The words the old window had, and others people use: each leads somewhere.
TEST_CASE("Settings: a setting is found by its old name and by other words for it", "[ui][settings-window][real-input]") {
    Settings s("find");
    s.find("folder");
    CHECK(s.page.shows("The open project and 1 more"));
    CHECK(s.page.shows("Finished videos go to"));
    CHECK(s.page.shows("Material library folder"));
    CHECK(s.page.shows("GEM-X folder"));
    CHECK(s.page.shows("Settings folder"));
    CHECK_FALSE(s.page.shows("Theme"));
    s.picked = "/Volumes/Work/Found";
    CHECK(s.press("Add a folder...") == 1); // what is found works where it is found
    s.find("nothing like it");
    CHECK(s.page.shows("Nothing found"));
    s.find("light");
    CHECK(s.press("Light") == 1);
    CHECK(s.app.appearance == app::AppearanceTheme::Light);
    s.find("accounts");
    s.page.click("Show");
    CHECK(s.there("##claude-add"));
    s.find("anthropic");
    s.page.click("Show");
    CHECK(s.page.shows("Leaves your Mac"));
    s.find("dark mode");
    s.page.click("Live picture"); // a page in the list ends the search
    CHECK(s.there("##live-quality"));

    for (const char* words : {"theme", "timeline track height", "save automatically", "autosave", "minutes", "update automatically", "check", "manual", "agents", "use claude",
                              "gemini", "sign in", "readable folders", "access", "downloads", "videos", "clean-up", "how much to keep", "disk space", "render scale",
                              "live quality", "target frame rate", "fps", "slow", "lowest scale", "anti-aliasing", "suspend", "blender", "blender-mcp", "substance designer",
                              "painter", "material library", "filmed takes", "licenses", "privacy", "password", "orchestrator", "reviewer", "agents at once", "claude path"}) {
        INFO(words);
        s.find(words);
        CHECK_FALSE(s.page.shows("Nothing found"));
    }
}

TEST_CASE("Settings: a narrow window has its pages in a choice at the top, and nothing is cut", "[ui][settings-window][real-input]") {
    Settings s("narrow", ImVec2(560.0f, 700.0f));
    CHECK_FALSE(s.there("Filmed takes"));
    s.page.click("##settings-page");
    s.page.click("Agents");
    CHECK(s.page.shows("Who works for you"));
    s.page.click("Find a setting");
    s.page.type("autosave"); // the box has the keyboard
    CHECK(s.page.shows("Save every"));
    s.page.click("Stop looking");
    CHECK(s.page.shows("Who works for you"));
    for (int i = 0; i < static_cast<int>(Section::Count); ++i) {
        s.go(static_cast<Section>(i));
        for (const auto& item : ui::e2e::ItemRegistry::get().items()) {
            INFO(i << " " << item.label);
            CHECK(item.rect.x1 <= 560.5f);
        }
    }
}

TEST_CASE("Settings: pictures of every page", "[.settings-look]") {
    const char* out = std::getenv("AVGEN_LOOK_DIR");
    REQUIRE(out != nullptr);
    for (const bool light : {false, true}) {
        for (const bool narrow : {false, true}) {
            Settings s("look", narrow ? ImVec2(560.0f, 760.0f) : ImVec2(880.0f, 620.0f));
            REQUIRE(s.accounts->add("Studio"));
            REQUIRE(s.accounts->add("Second"));
            REQUIRE(s.accounts->signIn(s.app.claude.accounts[0].id));
            s.settle();
            s.app.claude.readableFolders = {"~/Documents/AV Gen", "~/Music/Stems", "~/Pictures/References"};
            s.app.claude.agents.materialLibrary = "/Volumes/Work/Materials";
            s.app.claude.agents.reviewer.enabled = false;
            s.page.look.open(light);
            const auto save = [&](const std::string& name) {
                s.page.frames(6);
                s.page.look.save(fs::path(out) / fmt::format("{}-{}{}.png", name, narrow ? "narrow-" : "", light ? "light" : "dark"));
            };
            static constexpr const char* kNames[] = {"1-general", "2-assistant", "4-agents", "5-folders", "6-live-picture", "7-art-programs", "8-filmed-takes", "9-privacy"};
            for (int i = 0; i < static_cast<int>(Section::Count); ++i) {
                s.go(static_cast<Section>(i));
                save(kNames[i]);
            }
            s.uses = ai::AssistantKind::Gemini;
            s.go(Section::Assistant);
            save("3-assistant-gemini");
            if (!narrow) {
                s.find("folder");
                save("10-find");
            }
        }
    }
}
