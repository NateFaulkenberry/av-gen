// The app's own dialogs in the approved look, pressed: Go live, New project, the questions and the failures (ADR-3453).

#include "rendering/project_rig.hpp"
#include "rendering/ui_page.hpp"

#include "app/live_mode.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/shell/about.hpp"
#include "ui/shell/whats_new.hpp"
#include "ui/studio/performer_controls.hpp"
#include "ui/studio/project_surfaces.hpp"
#include "ui/workspace/perform_workspace.hpp"

#include <catch2/generators/catch_generators.hpp>
#include <imgui_internal.h>

#include <cstdlib>
#include <cstring>
#include <fstream>

using namespace avgen;
namespace fs = std::filesystem;
namespace st = avgen::ui::studio;
using nlohmann::json;
namespace shell = avgen::ui::shell;

namespace {

// Perform with its dialogs, over an engine with no device.
struct Show {
    testui::Page page;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    st::StudioStore store;
    app::PerformController controller{host, store};
    st::EnginePerformerPort port{engine};
    std::unique_ptr<api::Session> session;
    std::optional<ui::session::SessionClient> client;
    std::optional<ui::workspace::PerformWorkspace> perform;

    explicit Show(ImVec2 size = ImVec2(1100.0f, 760.0f)) : page(size) {
        auto made = api::Session::create(api::SessionOptions{}, host);
        REQUIRE(made.has_value());
        session = std::move(*made);
        client.emplace(*session);
        perform.emplace(*client, store, controller, port);
        store.session.project.state = "open";
        store.session.project.file = "/projects/tide/tide.json";
        store.session.project.writable = true;
        page.body = [this] {
            session->pump();
            client->beginFrame();
            perform->update(st::Clock::now(), 1.0 / 60.0);
            perform->drawSheets();
        };
    }
    void unsaved() { store.session.revisions.dirty = true; }
    void works(const char* label) {
        st::AgentTask t;
        t.label = label;
        t.assistant = "Claude";
        t.phase = st::AgentTask::Phase::Working;
        store.agents.tasks.push_back(t);
    }
};

struct Project {
    testui::Page page;
    testui::Rig rig;
    st::SurfaceState ui;
    st::SurfaceHost host;
    std::vector<std::string> copied;

    explicit Project(ImVec2 size = ImVec2(1100.0f, 760.0f)) : page(size) {
        host.pickFolder = [this](const fs::path&, std::function<void(std::string)> done) { done(rig.projects.string()); };
        host.copyText = [this](const std::string& words) { copied.push_back(words); };
        page.body = [this] {
            rig.service();
            st::drawProjectSurfaces(*rig.controller, rig.store, ui, host);
        };
    }
    [[nodiscard]] bool open() const { return rig.controller->appState().phase == st::AppPhase::Project; }
    template <typename Pred>
    bool until(Pred done) {
        for (int i = 0; i < 4000 && !done(); ++i) {
            page.frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        page.frames(2);
        return done();
    }
};

} // namespace

TEST_CASE("Go live waits for its answers, one press each", "[ui][dialogs][perform][adr3453]") {
    Show s;
    s.unsaved();
    s.works("Move the camera back");
    REQUIRE(s.store.session.dirty());
    REQUIRE(s.store.agents.writer() != nullptr);
    s.perform->requestGoLive();
    s.page.frames(4);
    CHECK(s.page.shows("Unsaved changes"));
    CHECK(s.page.shows("Claude is working"));
    CHECK(s.page.shows("\"Move the camera back\""));
    REQUIRE(s.page.find("Go live", 2) != nullptr); // Save and go live, Go live unsaved, Go live
    const auto confirm = [&] {
        for (const auto& item : ui::e2e::ItemRegistry::get().items()) {
            if (item.label == "Go live" && item.labelled) {
                return &item;
            }
        }
        return static_cast<const ui::e2e::Item*>(nullptr);
    };
    REQUIRE(confirm() != nullptr);
    CHECK(confirm()->disabled);
    s.page.key(ImGuiKey_Enter); // nor does Return pass it
    CHECK(s.perform->gate().state() == st::GoLiveState::Prompting);
    s.page.click("Go live unsaved");
    CHECK(s.page.shows("Going live without saving"));
    CHECK(confirm()->disabled); // the assistant is still working
    s.store.agents.tasks.clear();
    s.page.frames(3);
    CHECK(s.page.shows("No agent is working"));
    CHECK_FALSE(confirm()->disabled);
    s.page.key(ImGuiKey_Escape);
    CHECK(s.perform->gate().state() == st::GoLiveState::Cancelled);
    CHECK_FALSE(s.page.shows("Going live without saving"));
}

TEST_CASE("Go live can be pressed whichever the song's project reacts to", "[ui][dialogs][perform][adr3444][real-input]") {
    struct Case {
        const char* what;
        bool liveInput;    // what the project did last
        const char* press; // the answer pressed first, if one is
        bool gets;
    };
    const Case c = GENERATE(Case{"the song, as it was", false, nullptr, false}, Case{"live input, as it was", true, nullptr, true},
                            Case{"the song, pressed", true, "The song", false}, Case{"live input, pressed", false, "My live input", true});
    const bool small = GENERATE(false, true);
    INFO(c.what << (small ? ", small window" : ""));
    Show s(small ? ImVec2(900.0f, 420.0f) : ImVec2(1440.0f, 900.0f));
    ui::kit::ModalPolicy modals;
    s.perform->host.modals = &modals;
    s.perform->host.songAnswer = [&] { return std::optional<bool>(c.liveInput); };
    s.perform->requestGoLive();
    s.page.frames(8);
    CHECK(s.page.shows("This project has a song. React to"));
    if (c.press != nullptr) {
        s.page.click(c.press);
    }
    CHECK(s.perform->gate().reactsToInput() == std::optional<bool>(c.gets));
    ui::e2e::Query q; // as the window tests ask for it: the sheet has the same name as its button
    q.window = "###perform.golive";
    q.label = "Go live";
    q.exact = true;
    const ui::e2e::Item* go = ui::e2e::ItemRegistry::get().find(q);
    REQUIRE(go != nullptr);
    CHECK_FALSE(go->disabled);
    const ImGuiID id = go->id;
    const ImVec2 at = go->centre();
    ImGui::GetIO().AddMousePosEvent(at.x, at.y);
    s.page.frame();
    CHECK(ImGui::GetCurrentContext()->HoveredId == id);
    s.page.click(at);
    s.page.frames(4);
    CHECK(s.perform->gate().state() != st::GoLiveState::Prompting);
    CHECK_FALSE(s.page.shows("This project has a song"));
}

TEST_CASE("Go live says why it cannot, until that is closed", "[ui][dialogs][perform][adr3453]") {
    Show s;
    s.store.session.project.state = "none";
    s.perform->requestGoLive();
    s.page.frames(30);
    CHECK(s.page.shows("Open a project first"));
    for (const auto& item : ui::e2e::ItemRegistry::get().items()) {
        CHECK(item.label != "Go live"); // only the title says so
    }
    s.page.click("Close");
    CHECK_FALSE(s.page.shows("Open a project first"));
}

TEST_CASE("New project: a name, a folder and a song, then Create", "[ui][dialogs][studio][adr3453]") {
    Project p;
    const auto song = p.rig.songs / "a song with a rather long name that does not fit in the dialog, mixed again, final version 3.wav";
    const auto drums = p.rig.songs / "drums.wav";
    testui::writeWav(song, 220.0);
    testui::writeWav(drums, 110.0);
    p.host.pickAudioFiles = [&](std::function<void(std::vector<std::string>)> done) { done({song.string(), drums.string()}); };
    st::openNewProjectSheet(p.ui);
    p.page.frames(4);
    REQUIRE(p.page.find("Create") != nullptr);
    CHECK(p.page.find("Create")->disabled);
    p.page.type("Tide");
    p.page.click("Choose...");
    CHECK(p.page.shows("Creates "));
    p.page.click("Add...");
    REQUIRE(p.ui.audio.size() == 2);
    CHECK(p.page.shows("Main track"));
    CHECK(p.page.shows("Stem"));
    const ImGuiWindow* dialog = ImGui::FindWindowByName("New Project##studio");
    REQUIRE(dialog != nullptr);
    for (const auto& item : ui::e2e::ItemRegistry::get().items()) {
        if (item.labelled && item.rootWindow == "New Project##studio" && item.label != item.window &&
            item.label != "##dialog-close") {
            INFO(item.label);
            CHECK(item.rect.x1 <= static_cast<double>(dialog->Pos.x + dialog->Size.x - ui::kit::metrics().dialogPadX) + 0.5);
        }
    }
    p.page.click("##remove", 1);
    REQUIRE(p.ui.audio.size() == 1);
    CHECK(p.ui.audio[0] == song.string());
    CHECK(p.page.find("##describe") == nullptr);
    p.page.click("Describe it now");
    CHECK(p.page.find("##describe") != nullptr);
    p.page.click("An empty world");
    p.page.click("Create");
    REQUIRE(p.until([&] { return p.open(); }));
    CHECK_FALSE(p.page.shows("New project"));
}

TEST_CASE("New project: the X at a song's end says Remove, and takes that song away", "[ui][dialogs][studio]") {
    Project p;
    std::vector<std::string> songs;
    for (const char* name : {"kick.wav", "tide mix.wav", "bass.wav", "snare.wav"}) {
        songs.push_back((p.rig.songs / name).string());
        testui::writeWav(songs.back(), 110.0);
    }
    p.host.pickAudioFiles = [&](std::function<void(std::vector<std::string>)> done) { done(songs); };
    st::openNewProjectSheet(p.ui);
    p.page.frames(4);
    p.page.click("Add...");
    REQUIRE(p.ui.audio == songs);
    for (const std::size_t row : {std::size_t{3}, std::size_t{1}}) {
        const ui::e2e::Item* x = p.page.find("##remove", static_cast<int>(row));
        const ui::e2e::Item* name = p.page.find(std::filesystem::path(songs[row]).filename().string());
        REQUIRE(x != nullptr);
        REQUIRE(name != nullptr);
        CHECK(std::abs(x->centre().y - name->centre().y) <= 1.0f); // in that song's row
        CHECK_FALSE(p.page.shows("Remove"));
        p.page.move(x->centre());
        p.page.frames(90); // as long as a tooltip waits
        CHECK(p.page.shows("Remove"));
        p.page.click("##remove", static_cast<int>(row));
        songs.erase(songs.begin() + static_cast<std::ptrdiff_t>(row));
        CHECK(p.ui.audio == songs);
        p.page.move(ImVec2(2.0f, 2.0f));
        p.page.frames(3);
    }
}

TEST_CASE("Closing with unsaved changes asks, Don't save on its own at the left", "[ui][dialogs][studio][adr3453]") {
    Project p;
    st::openNewProjectSheet(p.ui);
    p.page.frames(4);
    p.page.type("Tide");
    p.page.click("Choose...");
    p.page.click("Create");
    REQUIRE(p.until([&] { return p.open(); }));
    REQUIRE(p.rig.op->session().call("parameter.set", json{{"path", "post/bloom/intensity"}, {"value", 0.77}}).success);
    REQUIRE(p.until([&] { return p.rig.store.session.dirty(); }));
    REQUIRE(p.rig.controller->close());
    REQUIRE(p.until([&] { return p.page.find("Don't save") != nullptr; }));
    const auto left = p.page.find("Don't save")->rect;
    const auto cancel = p.page.find("Cancel")->rect;
    CHECK(left.x1 + 40.0 < cancel.x0);
    p.page.key(ImGuiKey_Escape);
    p.page.frames(4);
    CHECK(p.open());
    REQUIRE(p.rig.controller->close());
    REQUIRE(p.until([&] { return p.page.find("Don't save") != nullptr; }));
    p.page.click("Don't save");
    CHECK(p.until([&] { return !p.open(); }));
}

TEST_CASE("Pictures of the dialogs", "[.dialogs-look][gpu]") {
    const char* dir = std::getenv("AVGEN_LOOK_DIR");
    REQUIRE(dir != nullptr);
    const fs::path out(dir);
    fs::create_directories(out);
    const auto shoot = [&](testui::Page& page, const std::string& name, bool light) {
        page.frames(4);
        page.look.open(light);
        page.frames(8);
        page.look.save(out / (name + ".png"));
    };
    for (const bool light : {false, true}) {
        const std::string tail = light ? "-light" : "";
        {
            Show s;
            s.unsaved();
            s.works("Move the camera back a little at the start, so more of the cliff can be seen from the front of the island, and wait there");
            s.perform->host.songAnswer = [] { return std::optional<bool>(false); };
            s.perform->requestGoLive();
            shoot(s.page, "1-go-live" + tail, light);
        }
        {
            Project p;
            testui::writeWav(p.rig.songs / "tide.wav", 220.0);
            testui::writeWav(p.rig.songs / "drums.wav", 110.0);
            p.host.pickAudioFiles = [&](std::function<void(std::vector<std::string>)> done) {
                done({(p.rig.songs / "tide.wav").string(), (p.rig.songs / "drums.wav").string()});
            };
            st::openNewProjectSheet(p.ui);
            p.page.frames(4);
            p.page.type("Night garden");
            p.page.click("Choose...");
            p.page.click("Add...");
            p.page.click("Describe it now");
            p.page.move(ImVec2(2.0f, 2.0f));
            shoot(p.page, "2-new-project" + tail, light);
        }
        {
            Project p;
            st::openNewProjectSheet(p.ui);
            p.page.frames(4);
            p.page.type("Night garden");
            p.page.click("Choose...");
            p.page.click("Create");
            REQUIRE(p.until([&] { return p.open(); }));
            REQUIRE(p.rig.op->session().call("parameter.set", json{{"path", "post/bloom/intensity"}, {"value", 0.77}}).success);
            REQUIRE(p.until([&] { return p.rig.store.session.dirty(); }));
            REQUIRE(p.rig.controller->close());
            REQUIRE(p.until([&] { return p.page.find("Don't save") != nullptr; }));
            p.page.move(ImVec2(2.0f, 2.0f));
            shoot(p.page, "3-save-changes" + tail, light);
        }
        {
            Project p;
            const fs::path broken = p.rig.projects / "Broken" / "Broken.json";
            fs::create_directories(broken.parent_path());
            std::ofstream(broken) << "{ \"scene\": ";
            (void)p.rig.controller->open(broken);
            REQUIRE(p.until([&] { return p.rig.controller->failure().has_value(); }));
            shoot(p.page, "4-did-not-open" + tail, light);
        }
        {
            testui::Page page(ImVec2(1100.0f, 760.0f));
            ui::kit::ModalPolicy modals;
            shell::WhatsNewDialog news;
            news.open({{"0.9.31", "2026-12-30", "The installer makes a folder for your projects."},
                       {"0.9.30", "2026-12-28", "Show setup is laid out in cards over the whole page, and says what needs a look in each card's heading."}},
                      "0.9.30");
            page.body = [&] { news.draw(modals); };
            shoot(page, "5-whats-new" + tail, light);
        }
        {
            testui::Page page(ImVec2(1100.0f, 760.0f));
            ui::kit::ModalPolicy modals;
            shell::AboutDialog about;
            about.open();
            const shell::AboutFacts facts{.version = "0.9.31", .revision = "4f31c02ab9de", .date = "2026-12-30", .buildType = "Release", .system = "macOS 27.3, Apple M3 Max"};
            page.body = [&] { about.draw(modals, facts); };
            shoot(page, "6-about" + tail, light);
        }
    }
}
