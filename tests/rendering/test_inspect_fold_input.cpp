// Inspect, now that Edit is folded into it (ADR-2940, ADR-2941): the editing half, the Problems tab, the gizmo's
// buttons and the Layers panel, driven by REAL ImGui mouse events (one event per frame) through the real
// `InspectWorkspace` and `InspectEditor`, a real operator session and a real engine. Nothing here calls the editor's
// methods: if Inspect does not draw "Add Light...", a draggable row, "Check project" or a Layers checkbox, or a click on
// one does not reach the project, this fails. On main (before the fold) none of it compiled: Inspect had no editor.
//
// Headless ImGui (docking on, no window, no GPU); the items are found by the label the widget was drawn with, through the
// Studio E2E item registry.

#include "api/session.hpp"
#include "api/show_state.hpp"
#include "api/view_host.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "rendering/imgui_errors.hpp"
#include "rendering/ui_page.hpp"
#include "ui/draft/draft_controls.hpp"
#include "ui/e2e/item_registry.hpp"
#include "ui/inspect/inspect_workspace.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/session/info_poller.hpp"
#include "ui/session/operator_session.hpp"
#include "ui/session/session_client.hpp"
#include "ui/studio/store.hpp"
#include "ui/workspace/inspect_editor.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <imgui_internal.h>

#include <chrono>
#include <filesystem>
#include <thread>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace us = avgen::ui::session;
namespace fs = std::filesystem;
namespace e2e = avgen::ui::e2e;

namespace {

// What Application's StudioViewHost does without a renderer: a scene with clouds and fog, and the hidden list kept.
class LayersView final : public api::ViewHost {
public:
    [[nodiscard]] api::ViewState viewState() const override {
        using rendering::DraftTreatment;
        const auto bits = [](std::initializer_list<DraftTreatment> list) {
            std::uint8_t b = 0;
            for (const DraftTreatment t : list) {
                b = static_cast<std::uint8_t>(b | rendering::draftBit(t));
            }
            return b;
        };
        api::ViewState s;
        s.mode = rendering::ViewMode::Full;
        s.declared = {{"clouds", "Clouds", DraftTreatment::Reduced, "",
                       bits({DraftTreatment::Full, DraftTreatment::Reduced, DraftTreatment::Hidden})},
                      {"volume", "Volumetric fog", DraftTreatment::Reduced, "",
                       bits({DraftTreatment::Full, DraftTreatment::Reduced, DraftTreatment::Hidden})},
                      {"crowd", "Crowd", DraftTreatment::Reduced, "", bits({DraftTreatment::Full, DraftTreatment::Reduced})}};
        s.present = {"clouds", "volume"};
        s.hidden = hidden;
        s.clock = api::ViewClock::Ambient;
        return s;
    }
    [[nodiscard]] std::optional<ai::ToolError> setViewMode(const api::ViewRequest& r) override {
        ++applied;
        hidden = r.hidden;
        return std::nullopt;
    }
    [[nodiscard]] std::optional<api::ViewportPose> viewportCamera() const override { return std::nullopt; }

    std::vector<std::string> hidden;
    int applied = 0;
};

struct Rig {
    fs::path home = fs::temp_directory_path() / ("avgen-inspect-fold-" + std::to_string(::getpid()));
    app::Engine engine{app::EngineMode::Offline};
    app::EditSystem edits;
    std::unique_ptr<api::LocalHost> host;
    std::unique_ptr<us::OperatorSession> op;
    std::unique_ptr<us::SessionClient> client;
    std::unique_ptr<us::InfoPoller> poller;
    ui::studio::StudioStore store;
    LayersView view;
    std::unique_ptr<ui::inspect::InspectWorkspace> inspect;
    std::unique_ptr<ui::workspace::InspectEditor> editor;
    std::unique_ptr<ui::draft::DraftControls> draft;
    ui::GizmoMode gizmo = ui::GizmoMode::Move;
    std::chrono::steady_clock::time_point now = std::chrono::steady_clock::time_point{} + std::chrono::hours{5};

    Rig() {
        fs::remove_all(home);
        fs::create_directories(home);
        edits.attach(&engine);
        host = std::make_unique<api::LocalHost>(engine);
        host->setViewHost(&view);
        us::OperatorRoots roots;
        roots.granted = {home};
        auto made = us::OperatorSession::create(*host, engine, edits, us::operatorSessionOptions(roots));
        REQUIRE(made.has_value());
        op = std::move(*made);
        op->session().pump();
        const auto created = op->session().call(
            "project.create", json{{"path", (home / "show" / "show.json").string()}, {"scene", "empty"}});
        INFO((created.error ? created.error->message : std::string{}));
        REQUIRE(created.success);
        client = std::make_unique<us::SessionClient>(op->session());
        poller = std::make_unique<us::InfoPoller>(*client);
        store.availability = us::AvailabilityCache(op->session());
        inspect = std::make_unique<ui::inspect::InspectWorkspace>(*client, store);
        editor = std::make_unique<ui::workspace::InspectEditor>(*client, store, *inspect);
        editor->edits = &edits;
        editor->host.transport = [] { return ui::edit::TransportFacts{}; };
        inspect->editor = editor.get();
        draft = std::make_unique<ui::draft::DraftControls>(*client, store);
        inspect->draft = draft.get();
        inspect->host.gizmoMode = [this]() -> ui::GizmoMode* { return &gizmo; };
        // The viewport window with the toolbar over it, as Application's canvas host draws it.
        inspect->host.drawCanvas = [this](ImGuiID, const std::function<bool(const ui::CanvasRect&)>& overlay) {
            if (ImGui::Begin("Viewport###inspect.canvas", nullptr, ImGuiWindowFlags_NoCollapse)) {
                const ImVec2 p = ImGui::GetWindowPos();
                const ImVec2 s = ImGui::GetWindowSize();
                ui::CanvasRect image;
                image.x = p.x;
                image.y = p.y + 24.0f;
                image.width = s.x;
                image.height = s.y - 24.0f;
                (void)overlay(image);
            }
            ImGui::End();
        };
    }
    ~Rig() {
        editor.reset();
        draft.reset();
        inspect.reset();
        poller.reset();
        client.reset();
        op.reset();
        std::error_code ec;
        fs::remove_all(home, ec);
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;

    // One frame of Studio's service half: the session, the info poll, Inspect's reads.
    void service() {
        now += std::chrono::milliseconds{16};
        op->session().pump();
        client->beginFrame();
        if (poller->tick(now) && poller->latest()) {
            (void)store.applyInfo(*poller->latest());
        }
        inspect->update(now);
        editor->update(now);
        draft->model().update(now, 0.016);
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
};

class Screen {
public:
    explicit Screen(Rig& rig) : rig_(&rig) {
        ctx_ = ImGui::CreateContext();
        testui::failOnImGuiErrors();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(1600.0f, 1000.0f);
        io.IniFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        fontsOk = ui::kit::loadFonts();
        e2e::ItemRegistry::get().enable(true);
    }
    ~Screen() {
        e2e::ItemRegistry::get().enable(false);
        ImGui::DestroyContext(ctx_);
    }
    Screen(const Screen&) = delete;
    Screen& operator=(const Screen&) = delete;
    bool fontsOk = false;

    void frame() {
        rig_->service();
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        const ImGuiID dock = ImGui::DockSpaceOverViewport(0, nullptr, ImGuiDockNodeFlags_None);
        rig_->inspect->draw(dock, first_);
        first_ = false;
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
    void move(ImVec2 p) {
        ImGui::GetIO().AddMousePosEvent(p.x, p.y);
        frame();
    }
    void press(ImVec2 p) {
        move(p);
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        frame();
    }
    void release() {
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        frame();
    }
    void click(ImVec2 p) {
        press(p);
        release();
        frames(2);
    }
    // The centre of the nth reachable item with this shown label in a window ({-1,-1} when it is not drawn).
    ImVec2 centreOf(const std::string& window, const std::string& label, int index = 0, bool exact = true,
                    bool fullLabel = false) {
        e2e::Query q;
        q.window = window;
        q.label = label;
        q.exact = exact;
        q.fullLabel = fullLabel;
        q.index = index;
        const e2e::Item* it = e2e::ItemRegistry::get().find(q);
        return it != nullptr ? it->centre() : ImVec2(-1.0f, -1.0f);
    }
    // Waits (drawing frames) for the item, then clicks it.
    bool clickItem(const std::string& window, const std::string& label, int index = 0) {
        ImVec2 at(-1.0f, -1.0f);
        if (!until([&] {
                at = centreOf(window, label, index);
                return at.x >= 0.0f;
            })) {
            return false;
        }
        click(at);
        return true;
    }

private:
    Rig* rig_;
    ImGuiContext* ctx_ = nullptr;
    bool first_ = true;
};

constexpr const char* kInspector = "###inspect.inspector";

// A project open and Inspect current, the rows read.
bool ready(Rig& rig, Screen& screen) {
    if (!screen.until([&] { return rig.store.session.projectOpen(); })) {
        return false;
    }
    (void)rig.store.setWorkspace(ui::shell::WorkspaceId::Inspect);
    screen.frames(30);
    return rig.store.workspace.current == ui::shell::WorkspaceId::Inspect;
}

} // namespace

TEST_CASE("Inspect: Add Light... adds a light, and a drag on its row is one history entry", "[ui][inspect][fold][adr2940]") {
    Rig rig;
    Screen screen(rig);
    REQUIRE(screen.fontsOk);
    REQUIRE(ready(rig, screen));

    // The inspector says so when nothing is selected, and the light actions are there.
    const std::size_t before = rig.edits.history().undoSize();
    REQUIRE(screen.clickItem(kInspector, "Add Light..."));
    REQUIRE(screen.clickItem("", "Point"));
    screen.frames(30);
    INFO("note: " << rig.editor->lightNote() << "; undo " << rig.edits.history().undoSize() << " vs " << before << "; inspector has: " << e2e::ItemRegistry::get().near(kInspector, 60));
    REQUIRE(screen.until([&] { return rig.store.workspace.project.selection.refs().size() == 1; }));
    const ui::SelectionRef added = rig.store.workspace.project.selection.refs().front();
    CHECK(added.kind == ui::SelectionRef::Kind::Light);
    CHECK(added.name == "Point Light");
    CHECK(rig.edits.history().undoSize() == before + 1); // the add is one entry

    // Its rows are drawn, from the editable inspector Edit had.
    REQUIRE(screen.until([&] { return rig.editor->rowsDrawn() > 2; }));
    // The Intensity slider (the second value widget: the first is Enabled's checkbox): press, move across it a few frames,
    // release. One gesture is one entry.
    ImVec2 at(-1.0f, -1.0f);
    REQUIRE(screen.until([&] {
        at = screen.centreOf(kInspector, "##v", 1, true, true);
        return at.x >= 0.0f;
    }));
    const std::size_t beforeDrag = rig.edits.history().undoSize();
    screen.press(at);
    for (int i = 1; i <= 6; ++i) {
        screen.move(ImVec2(at.x + 6.0f * static_cast<float>(i), at.y));
    }
    screen.release();
    screen.frames(10);
    CHECK(rig.edits.history().undoSize() == beforeDrag + 1);
}

TEST_CASE("Inspect: Check project in the Problems tab runs Validate", "[ui][inspect][fold][adr2940]") {
    Rig rig;
    Screen screen(rig);
    REQUIRE(screen.fontsOk);
    REQUIRE(ready(rig, screen));
    rig.inspect->showBottom(ui::inspect::InspectWorkspace::Bottom::Problems);
    screen.frames(3);
    CHECK_FALSE(rig.editor->problems().validated());
    REQUIRE(screen.clickItem("###inspect.problems", "Check project"));
    CHECK(screen.until([&] { return rig.editor->problems().validated(); }));
}

TEST_CASE("Inspect: the toolbar's Rotate button sets the gizmo's mode", "[ui][inspect][fold][adr2940]") {
    Rig rig;
    Screen screen(rig);
    REQUIRE(screen.fontsOk);
    REQUIRE(ready(rig, screen));
    CHECK(rig.gizmo == ui::GizmoMode::Move);
    REQUIRE(screen.clickItem("###inspect.canvas", "Rotate"));
    CHECK(rig.gizmo == ui::GizmoMode::Rotate);
    REQUIRE(screen.clickItem("###inspect.canvas", "Scale"));
    CHECK(rig.gizmo == ui::GizmoMode::Scale);
}

TEST_CASE("Inspect: a Layers checkbox hides the clouds, Show all brings them back", "[ui][inspect][fold][layers][adr2941]") {
    Rig rig;
    Screen screen(rig);
    REQUIRE(screen.fontsOk);
    REQUIRE(ready(rig, screen));
    // Only what the scene has, and only what can be hidden: clouds and fog, not the crowd.
    INFO("report known " << rig.draft->model().report().known << ", declared " << rig.draft->model().report().declared.size() << ", present " << rig.draft->model().report().present.size());
    screen.frames(20);
    INFO("layers has: " << e2e::ItemRegistry::get().near("###inspect.layers", 40));
    REQUIRE(screen.until([&] { return screen.centreOf("###inspect.layers", "Clouds").x >= 0.0f; }));
    CHECK(screen.centreOf("###inspect.layers", "Fog").x >= 0.0f);
    CHECK(screen.centreOf("###inspect.layers", "Crowd").x < 0.0f);
    CHECK(rig.view.hidden.empty());

    REQUIRE(screen.clickItem("###inspect.layers", "Clouds"));
    CHECK(screen.until([&] { return rig.view.hidden == std::vector<std::string>{"clouds"}; }));
    // The layer is off in the engine's report, the panel's title says so, and nothing was written to the project.
    CHECK(screen.until([&] { return rig.draft->model().report().hidden == std::vector<std::string>{"clouds"}; }));
    CHECK(ui::draft::layersTitle(rig.draft->model().report()) == "Layers (1 off)");
    CHECK_FALSE(rig.store.session.dirty());

    REQUIRE(screen.clickItem("###inspect.layers", "Show all"));
    CHECK(screen.until([&] { return rig.view.hidden.empty() && rig.draft->model().report().hidden.empty(); }));
}

TEST_CASE("Inspect, as pictures", "[.inspect-look]") {
    const char* out = std::getenv("AVGEN_LOOK_DIR");
    REQUIRE(out != nullptr);
    const bool light = std::getenv("AVGEN_LOOK_LIGHT") != nullptr;
    using Bottom = ui::inspect::InspectWorkspace::Bottom;
    struct Shot {
        const char* file;
        Bottom bottom;
        ImVec2 size;
    };
    for (const Shot& shot : {Shot{"inspect-assets", Bottom::Assets, {1440.0f, 860.0f}}, Shot{"inspect-stems", Bottom::Stems, {1440.0f, 860.0f}},
                             Shot{"inspect-problems", Bottom::Problems, {1440.0f, 860.0f}}, Shot{"inspect-history", Bottom::History, {1440.0f, 860.0f}},
                             Shot{"inspect-small", Bottom::Assets, {1280.0f, 760.0f}}}) {
        INFO(shot.file);
        Rig rig;
        REQUIRE(rig.engine.loadProject(fs::path(AVGEN_SOURCE_DIR) / "tests/fixtures/city/night-shift.json").has_value());
        bool clean = false;
        rig.inspect->host.cleanView = [&clean] { return &clean; };
        rig.inspect->host.view = [] { return scene::ViewportView{scene::ViewportCamera::Editor, scene::kNoCamera}; };
        rig.inspect->host.rigs = [&rig] {
            const scene::Composition* c = rig.engine.composition();
            return c != nullptr ? c->cameraDirection().cameras : std::vector<scene::CameraRig>{};
        };
        rig.inspect->host.transportHooks.transport = [] {
            ui::edit::TransportFacts t;
            t.position = 83.4;
            t.duration = 211.0;
            t.volume = 0.8f;
            return t;
        };
        testui::Page page(shot.size);
        page.look.open(light);
        ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        bool first = true;
        page.body = [&] {
            rig.service();
            const ImGuiID dock = ImGui::DockSpaceOverViewport(0, nullptr, ImGuiDockNodeFlags_None);
            rig.inspect->draw(dock, first);
            first = false;
        };
        page.frames(30);
        (void)rig.store.setWorkspace(ui::shell::WorkspaceId::Inspect);
        page.frames(60);
        if (shot.bottom == Bottom::History) {
            for (const char* kind : {"Point", "Spot"}) {
                page.click("Add Light...");
                page.click(kind);
                page.frames(20);
            }
        }
        rig.inspect->showBottom(shot.bottom);
        page.frames(20);
        if (shot.bottom == Bottom::Problems) {
            page.click("###check");
            page.frames(60);
        }
        if (const e2e::Item* row = page.find("##row", 1); row != nullptr) {
            page.click(row->centre());
            page.frames(40);
        }
        page.click("###lights");
        page.frames(4);
        page.look.save(fs::path(out) / (std::string(shot.file) + (light ? "-light.png" : ".png")));
    }
}
