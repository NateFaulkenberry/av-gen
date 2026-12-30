// ADR-3398: the harmony's controls, in Perform and in the inspector's harmony group, clicked and dragged with real ImGui
// mouse events through the real workspaces and engine. Headless ImGui, no window, no MIDI port and no sound device.

#include "api/session.hpp"
#include "api/view_host.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/live_mode.hpp"
#include "ui/e2e/item_registry.hpp"
#include "ui/harmony_controls.hpp"
#include "ui/inspect/inspect_workspace.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/session/info_poller.hpp"
#include "ui/session/operator_session.hpp"
#include "ui/session/session_client.hpp"
#include "ui/studio/perform_rides.hpp"
#include "ui/studio/performer_controls.hpp"
#include "ui/studio/store.hpp"
#include "ui/workspace/inspect_editor.hpp"
#include "ui/workspace/perform_workspace.hpp"
#include "ui/world_panel.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <imgui.h>
#include <imgui_internal.h>
#include <implot.h>

#include <chrono>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;
namespace st = avgen::ui::studio;
namespace us = avgen::ui::session;
namespace e2e = avgen::ui::e2e;

namespace {

const json kBlock = json::parse(R"({ "wheels": [ { "builtIn": "semitones", "name": "First" },
                                                 { "builtIn": "warm", "name": "Second" } ],
                                     "transition": 1.0 })");

const e2e::Item* find(const std::string& label) {
    if (label == "##wheel") { // a combo box is recorded without its label
        for (const e2e::Item& i : e2e::ItemRegistry::get().items()) {
            if (i.id == ImHashStr("##wheel", 0, ImHashStr("harmony", 0, i.windowId)) && i.reachable()) {
                return &i;
            }
        }
        return nullptr;
    }
    e2e::Query q;
    q.label = label;
    q.exact = true;
    q.fullLabel = true;
    return e2e::ItemRegistry::get().find(q);
}

float base(app::Engine& e, const char* path) {
    const params::IParameter* p = e.params().find(path);
    REQUIRE(p != nullptr);
    return p->baseComponent(0);
}

// Perform on its own: an engine with no window and no device, ImGui with no renderer.
struct Page {
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    st::StudioStore store;
    app::PerformController controller{host, store};
    st::EnginePerformerPort port{engine};
    std::unique_ptr<api::Session> session;
    std::optional<us::SessionClient> client;
    ImGuiContext* ctx = nullptr;
    std::optional<ui::workspace::PerformWorkspace> perform;

    Page() {
        auto made = api::Session::create(api::SessionOptions{}, host);
        REQUIRE(made.has_value());
        session = std::move(*made);
        client.emplace(*session);
        ctx = ImGui::CreateContext();
        ImPlot::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(1600.0f, 1100.0f);
        io.IniFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        REQUIRE(ui::kit::loadFonts());
        e2e::ItemRegistry::get().enable(true);
        perform.emplace(*client, store, controller, port);
    }
    ~Page() {
        e2e::ItemRegistry::get().enable(false);
        perform.reset();
        ImPlot::DestroyContext();
        ImGui::DestroyContext(ctx);
    }
    void frame() {
        session->pump();
        client->beginFrame();
        ImGuiIO& io = ImGui::GetIO();
        io.DeltaTime = 1.0f / 60.0f;
        perform->update(st::Clock::now(), 1.0 / 60.0);
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
        ImGui::SetNextWindowSize(io.DisplaySize);
        perform->draw(0);
        ImGui::Render();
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
    void click(ImVec2 at) {
        ImGuiIO& io = ImGui::GetIO();
        io.AddMousePosEvent(at.x, at.y);
        frame();
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        frame();
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        frame();
        frame();
    }
};


// A Live engine with a project open, Inspect drawn as Studio draws it.
struct Rig {
    fs::path home = fs::temp_directory_path() / ("avgen-harmony-ui-" + std::to_string(::getpid()));
    app::Engine engine{app::EngineMode::Live};
    app::EditSystem edits;
    std::unique_ptr<api::LocalHost> host;
    std::unique_ptr<us::OperatorSession> op;
    std::unique_ptr<us::SessionClient> client;
    std::unique_ptr<us::InfoPoller> poller;
    ui::studio::StudioStore store;
    std::unique_ptr<ui::inspect::InspectWorkspace> inspect;
    std::unique_ptr<ui::workspace::InspectEditor> editor;
    ImGuiContext* ctx = nullptr;
    bool first = true;
    std::string text; // every word the last frame drew
    std::chrono::steady_clock::time_point now = std::chrono::steady_clock::time_point{} + std::chrono::hours{5};

    Rig() {
        engine.setLiveControl(false);
        fs::remove_all(home);
        fs::create_directories(home);
        edits.attach(&engine);
        host = std::make_unique<api::LocalHost>(engine);
        us::OperatorRoots roots;
        roots.readRoots = {home};
        roots.granted = {home};
        auto made = us::OperatorSession::create(*host, engine, edits, us::operatorSessionOptions(roots));
        REQUIRE(made.has_value());
        op = std::move(*made);
        op->session().pump();
        REQUIRE(op->session()
                    .call("project.create", json{{"path", (home / "show" / "show.json").string()}, {"scene", "empty"}})
                    .success);
        client = std::make_unique<us::SessionClient>(op->session());
        poller = std::make_unique<us::InfoPoller>(*client);
        store.availability = us::AvailabilityCache(op->session());
        inspect = std::make_unique<ui::inspect::InspectWorkspace>(*client, store);
        editor = std::make_unique<ui::workspace::InspectEditor>(*client, store, *inspect);
        editor->edits = &edits;
        editor->host.transport = [] { return ui::edit::TransportFacts{}; };
        inspect->editor = editor.get();

        ctx = ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(1600.0f, 1000.0f);
        io.IniFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        REQUIRE(ui::kit::loadFonts());
        e2e::ItemRegistry::get().enable(true);
    }
    ~Rig() {
        e2e::ItemRegistry::get().enable(false);
        editor.reset();
        inspect.reset();
        ImGui::DestroyContext(ctx);
        poller.reset();
        client.reset();
        op.reset();
        std::error_code ec;
        fs::remove_all(home, ec);
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;

    void frame() {
        now += std::chrono::milliseconds{16};
        op->session().pump();
        client->beginFrame();
        if (poller->tick(now) && poller->latest()) {
            (void)store.applyInfo(*poller->latest());
        }
        inspect->update(now);
        editor->update(now);
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        const ImGuiID dock = ImGui::DockSpaceOverViewport(0, nullptr, ImGuiDockNodeFlags_None);
        ImGui::LogToClipboard();
        inspect->draw(dock, first);
        text = ImGui::GetCurrentContext()->LogBuffer.c_str();
        ImGui::LogFinish();
        first = false;
        ImGui::Render();
        for (ImTextureData* t : ImGui::GetPlatformIO().Textures) {
            if (t->Status == ImTextureStatus_WantCreate || t->Status == ImTextureStatus_WantUpdates) {
                t->SetTexID(static_cast<ImTextureID>(1));
                t->SetStatus(ImTextureStatus_OK);
            } else if (t->Status == ImTextureStatus_WantDestroy) {
                t->SetTexID(ImTextureID_Invalid);
                t->SetStatus(ImTextureStatus_Destroyed);
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    void frames(int n) {
        for (int i = 0; i < n; ++i) {
            frame();
        }
    }
    template <typename Pred>
    bool until(Pred done, int maxFrames = 600) {
        for (int i = 0; i < maxFrames && !done(); ++i) {
            frame();
        }
        return done();
    }
    bool ready() {
        if (!until([&] { return store.session.projectOpen(); })) {
            return false;
        }
        (void)store.setWorkspace(ui::shell::WorkspaceId::Inspect);
        frames(60);
        return true;
    }
    bool click(const std::string& label) {
        const e2e::Item* item = nullptr;
        if (!until([&] { return (item = find(label)) != nullptr; }, 200)) {
            return false;
        }
        const ImVec2 at = item->centre();
        ImGui::GetIO().AddMousePosEvent(at.x, at.y);
        frame();
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        frame();
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        frames(30);
        return true;
    }
};

} // namespace

TEST_CASE("Perform: the colour wheel is chosen, its fade dragged and the colours held", "[ui][perform][harmony][adr3398]") {
    Page page;
    page.frame();
    page.frame();
    const e2e::Item* wheel = find("##wheel");
    REQUIRE(wheel != nullptr); // there without a harmony too
    CHECK(wheel->disabled);
    REQUIRE(find("##lock") != nullptr);
    CHECK(find("##lock")->disabled);

    REQUIRE(page.engine.applyProjectBlocks({{"harmony", kBlock}}).has_value());
    page.frame();
    page.frame();
    wheel = find("##wheel");
    REQUIRE(wheel != nullptr);
    CHECK_FALSE(wheel->disabled);
    page.click(wheel->centre());
    REQUIRE(find("Second") != nullptr);
    page.click(find("Second")->centre());
    CHECK(base(page.engine, "harmony/wheel") == 1.0f);

    page.click(find("##lock")->centre());
    CHECK(base(page.engine, "harmony/lock") == 1.0f);
    page.click(find("##lock")->centre());
    CHECK(base(page.engine, "harmony/lock") == 0.0f);

    // The first slider under the wheel: how long a change of chord takes.
    const e2e::Item* fade = nullptr;
    for (const e2e::Item& i : e2e::ItemRegistry::get().items()) {
        if (i.label == "##v" && i.order > find("##wheel")->order) {
            fade = &i;
            break;
        }
    }
    REQUIRE(fade != nullptr);
    page.click(ImVec2(fade->rect.x0 + 0.75f * (fade->rect.x1 - fade->rect.x0), fade->centre().y));
    CHECK(base(page.engine, "harmony/transition") > 5.0f);
    CHECK(base(page.engine, "harmony/transition") < 7.0f);
}

TEST_CASE("A wheel chosen during a show is asked about at its end, not marked unsaved", "[ui][perform][harmony][adr3398]") {
    app::Engine engine{app::EngineMode::Offline};
    REQUIRE(engine.applyProjectBlocks({{"harmony", kBlock}}).has_value());
    st::EnginePerformerPort port{engine};
    st::ShowRides rides;
    rides.begin(port);
    port.quiet = true;
    const auto revision = engine.revisions().project;
    REQUIRE(port.write(st::PerformerControl::HarmonyWheel, 1.0));
    REQUIRE(port.write(st::PerformerControl::HarmonyLock, 1.0));
    CHECK(engine.revisions().project == revision);
    const auto changes = rides.changes(port);
    REQUIRE(changes.size() == 2);
    CHECK(changes[0].text == "Colour wheel: 1 to 2");
    CHECK(changes[1].text == "Hold colours: off to on");
    rides.putBack(port);
    CHECK(base(engine, "harmony/wheel") == 0.0f);
    CHECK(base(engine, "harmony/lock") == 0.0f);
}

TEST_CASE("Inspect: the harmony group's wheel is chosen as one undoable step", "[ui][inspect][harmony][adr3398]") {
    Rig rig;
    rig.editor->host.harmonyWheel = [&](const std::function<void(const std::string&, float)>& choose) {
        ui::drawHarmonyWheel(rig.engine, [&](const params::IParameter& p, float value) { choose(p.path(), value); });
    };
    REQUIRE(rig.op->session().call("harmony.set", kBlock).success);
    REQUIRE(rig.ready());
    const e2e::Item* group = nullptr;
    REQUIRE(rig.until([&] {
        for (const e2e::Item& i : e2e::ItemRegistry::get().items()) {
            if (i.label.ends_with("###grp.harmony") && i.reachable()) {
                group = &i;
                return true;
            }
        }
        return false;
    }));
    REQUIRE(rig.click(group->label));
    const std::size_t before = rig.edits.history().undoSize();
    REQUIRE(rig.click("##wheel"));
    REQUIRE(rig.click("Second"));
    CHECK(rig.until([&] { return base(rig.engine, "harmony/wheel") == 1.0f; }, 200));
    CHECK(rig.edits.history().undoSize() == before + 1);
    REQUIRE(rig.edits.execute(app::EditAction::Undo, rig.engine));
    CHECK(base(rig.engine, "harmony/wheel") == 0.0f);
}

TEST_CASE("Why a value moves names the chord", "[ui][harmony][adr3398]") {
    app::Engine engine{app::EngineMode::Offline};
    REQUIRE(engine.applyProjectBlocks({{"harmony", kBlock}}).has_value());
    CHECK(ui::influencesOf(engine, "post/bloom/threshold").empty());
    json bound = kBlock;
    bound["bindings"] = json::array({{{"color", "third"}, {"target", "post/bloom/threshold"}}});
    REQUIRE(engine.applyProjectBlocks({{"harmony", bound}}).has_value());
    const auto why = ui::influencesOf(engine, "post/bloom/threshold");
    REQUIRE(why.size() == 1);
    CHECK(why[0].kind == ui::Influence::Kind::Harmony);
    CHECK(why[0].source == "the chord's third");
}
