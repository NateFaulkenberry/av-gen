// A placed volume in Inspect (ADR-3176), driven by REAL ImGui mouse events, one per frame, through the real
// `InspectWorkspace` and `InspectEditor`, a real operator session and a real engine: Add Effect... offers "Add volume", the
// card's Grid row is a picker over the scene's grid fields, and a pick reaches the project as one undoable edit that the
// engine's renderer reads (the effect's grid name in its `mediaSource`). Nothing here calls the editor's methods.
//
// Headless ImGui (docking on, no window, no GPU); the items are found by the label the widget was drawn with, through the
// Studio E2E item registry.

#include "api/session.hpp"
#include "api/show_state.hpp"
#include "api/view_host.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "world/atmospherics.hpp"
#include "world/effects/effect_registry.hpp"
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

struct Rig {
    fs::path home = fs::temp_directory_path() / ("avgen-volume-input-" + std::to_string(::getpid()));
    app::Engine engine{app::EngineMode::Offline};
    app::EditSystem edits;
    std::unique_ptr<api::LocalHost> host;
    std::unique_ptr<us::OperatorSession> op;
    std::unique_ptr<us::SessionClient> client;
    std::unique_ptr<us::InfoPoller> poller;
    ui::studio::StudioStore store;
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
    // The left end of an item, by its label: a tree head spans the row and the Up, Down and Remove buttons sit over its
    // middle and right, so its centre is a button's.
    ImVec2 leftOf(const std::string& window, const std::string& label, bool exact) {
        e2e::Query q;
        q.window = window;
        q.label = label;
        q.exact = exact;
        const e2e::Item* it = e2e::ItemRegistry::get().find(q);
        return it != nullptr ? ImVec2(it->rect.x0 + 24.0f, 0.5f * (it->rect.y0 + it->rect.y1)) : ImVec2(-1.0f, -1.0f);
    }
    // Scrolls the window under the pointer (wheel events, one per frame) until the item is reachable.
    bool scrollTo(const std::string& window, const std::string& label, int index, bool exact, bool fullLabel,
                  ImVec2 over) {
        for (int i = 0; i < 80; ++i) {
            if (centreOf(window, label, index, exact, fullLabel).x >= 0.0f) {
                return true;
            }
            ImGui::GetIO().AddMousePosEvent(over.x, over.y);
            ImGui::GetIO().AddMouseWheelEvent(0.0f, -2.0f);
            frames(2);
        }
        return centreOf(window, label, index, exact, fullLabel).x >= 0.0f;
    }
    // The first bare widget (one that reports no label, as a combo does) under a card's head, right of its label column.
    // Returns its centre, or (-1,-1) while it is not reachable.
    ImVec2 comboUnder(const std::string& window, const std::string& headLabel) {
        e2e::Query q;
        q.window = window;
        q.label = headLabel;
        q.exact = true;
        const e2e::Item* head = e2e::ItemRegistry::get().find(q);
        if (head == nullptr) {
            return ImVec2(-1.0f, -1.0f);
        }
        for (const e2e::Item& it : e2e::ItemRegistry::get().items()) {
            if (it.order > head->order && it.window == head->window && !it.labelled && !it.disabled && it.reachable() &&
                it.rect.y0 >= head->rect.y1 - 1.0f && it.rect.x0 > head->rect.x0 + 60.0f) {
                return it.centre();
            }
        }
        return ImVec2(-1.0f, -1.0f);
    }
    // Wheels the window one notch at a time until comboUnder finds the widget.
    bool scrollToComboUnder(const std::string& window, const std::string& headLabel, ImVec2 over) {
        for (int i = 0; i < 40; ++i) {
            if (comboUnder(window, headLabel).x >= 0.0f) {
                return true;
            }
            ImGui::GetIO().AddMousePosEvent(over.x, over.y);
            ImGui::GetIO().AddMouseWheelEvent(0.0f, -1.0f);
            frames(2);
        }
        return comboUnder(window, headLabel).x >= 0.0f;
    }
    // Waits (drawing frames) for the item, then clicks it.
    bool clickItem(const std::string& window, const std::string& label, int index = 0, bool exact = true) {
        ImVec2 at(-1.0f, -1.0f);
        if (!until([&] {
                at = centreOf(window, label, index, exact);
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

// A project open with a grid and a field that reads it, Inspect current, the Environment inspected.
bool ready(Rig& rig, Screen& screen) {
    if (!screen.until([&] { return rig.store.session.projectOpen(); })) {
        return false;
    }
    const json patch = json::array(
        {{{"op", "add"}, {"path", "/grids"},
          {"value", json::array({json{{"name", "plume"}, {"mode", "scalar"}, {"resolution", {4, 4, 4}},
                                      {"boundsMin", {-1, -1, -1}}, {"boundsMax", {1, 1, 1}}}})}},
         {{"op", "add"}, {"path", "/nodes/-"},
          {"value", json{{"name", "plumeDensity"}, {"kind", "field"}, {"field", {{"kind", "grid"}, {"reference", "plume"}}}}}}});
    const auto patched = rig.op->session().call("document.patch", json{{"document", "scene"}, {"patch", patch}});
    if (!patched.success) {
        return false;
    }
    (void)rig.store.setWorkspace(ui::shell::WorkspaceId::Inspect);
    rig.store.workspace.project.subject.kind = ui::studio::InspectedSubject::Kind::Element;
    rig.store.workspace.project.subject.element = "environment";
    rig.store.workspace.project.subject.id = "environment";
    screen.frames(30);
    return rig.store.workspace.current == ui::shell::WorkspaceId::Inspect;
}

std::vector<world::EffectInstance> effectsOf(Rig& rig) { return rig.engine.capturedEffects(); }

} // namespace

TEST_CASE("Inspect: a person adds a volume and picks its grid with the mouse, and the renderer is handed the name",
          "[ui][inspect][volume][adr3176]") {
    Rig rig;
    Screen screen(rig);
    REQUIRE(screen.fontsOk);
    REQUIRE(ready(rig, screen));

    // Open the Effects section, and add a volume through the menu.
    REQUIRE(screen.clickItem(kInspector, "Effects", 0, false));
    const std::size_t before = rig.edits.history().undoSize();
    REQUIRE(screen.clickItem(kInspector, "Add Effect..."));
    REQUIRE(screen.clickItem("", "Atmosphere"));
    REQUIRE(screen.clickItem("", "Volume"));
    REQUIRE(screen.until([&] { return effectsOf(rig).size() == 1; }));
    CHECK(effectsOf(rig)[0].kind == world::EffectKind::Volume);
    CHECK(effectsOf(rig)[0].values.getText("volume/grid").empty());
    CHECK(rig.edits.history().undoSize() == before + 1);

    // Open the card, and pick the scene's grid in its Grid row.
    // The card opens by its head, `<name>  (<type>)`; a looser match would find the Environment's own "Volumetric" rows.
    REQUIRE(screen.until([&] { return screen.leftOf(kInspector, "Volume  (Volume)", true).x >= 0.0f; }));
    // Click the head until the card is open (a click that lands on one of its Up, Down or Remove buttons does not open it);
    // the head says whether it is open, so a click is never made on an open card.
    const auto headOpen = [&] {
        e2e::Query q;
        q.window = kInspector;
        q.label = "Volume  (Volume)";
        q.exact = true;
        const e2e::Item* it = e2e::ItemRegistry::get().find(q);
        return it != nullptr && it->opened;
    };
    for (const float offset : {24.0f, 12.0f, 48.0f}) {
        if (headOpen()) {
            break;
        }
        ImVec2 at = screen.leftOf(kInspector, "Volume  (Volume)", true);
        at.x += offset - 24.0f;
        screen.click(at);
        screen.frames(3);
    }
    INFO("the card head is " << (headOpen() ? "open" : "closed") << " after the clicks");
    const ImVec2 over = screen.centreOf(kInspector, "Enabled", 0, true);
    REQUIRE(over.x >= 0.0f);
    const bool rowDrawn = screen.scrollToComboUnder(kInspector, "Volume  (Volume)", over);
    INFO("the inspector has: " << e2e::ItemRegistry::get().near(kInspector, 120));
    REQUIRE(rowDrawn);
    {
        std::string dump;
        e2e::Query hq;
        hq.window = kInspector;
        hq.label = "Volume  (Volume)";
        hq.exact = true;
        const e2e::Item* h = e2e::ItemRegistry::get().find(hq);
        for (const e2e::Item& it : e2e::ItemRegistry::get().items()) {
            if (h != nullptr && it.order >= h->order && it.order < h->order + 14) {
                dump += "  [" + it.label + "] x" + std::to_string(static_cast<int>(it.rect.x0)) + "-" +
                        std::to_string(static_cast<int>(it.rect.x1)) + " y" + std::to_string(static_cast<int>(it.rect.y0)) + "-" +
                        std::to_string(static_cast<int>(it.rect.y1)) + (it.labelled ? "" : " bare") + "\n";
            }
        }
        const ImVec2 at = screen.comboUnder(kInspector, "Volume  (Volume)");
        INFO("clicking " << at.x << "," << at.y << "\n" << dump);
        screen.click(at);
        screen.frames(3);
        INFO("after the click the registry has: " << e2e::ItemRegistry::get().near("", 60));
        // The pick is the one in the combo's own popup: the Outliner lists the same grid name, earlier in the frame.
        e2e::Query nq;
        nq.label = "(none)";
        nq.exact = true;
        const e2e::Item* none = e2e::ItemRegistry::get().find(nq);
        REQUIRE(none != nullptr);
        const std::string popup = none->window; // a copy: the registry is rebuilt every frame
        REQUIRE(screen.clickItem(popup, "plumeDensity"));
    REQUIRE(screen.until([&] { return effectsOf(rig).size() == 1 && effectsOf(rig)[0].values.getText("volume/grid") == "plumeDensity"; }));
    }
    CHECK(rig.edits.history().undoSize() == before + 2); // one pick, one entry

    // The renderer's frame carries the name beside the slot.
    world::AtmosphericFrame frame{};
    const std::vector<world::EffectInstance> list = effectsOf(rig);
    world::buildAtmosphericFrame(list, world::EffectContext{}, frame);
    REQUIRE(frame.mediumCount == 1);
    CHECK(std::string(frame.mediaSource[0].grid) == "plumeDensity");
}
