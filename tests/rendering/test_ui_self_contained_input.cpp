// Overview's "Outside this project": Import on a row and Import all, driven by REAL ImGui mouse events (one event per
// frame) through the real `drawProjectWorkspace`, the real `ProjectController` and a real operator session on a real
// engine (ADR-2790..2793). Nothing here calls the controller's methods: if Overview does not draw an Import button, or
// the button does not reach the project, this fails.
//
// Headless ImGui (docking on, no window, no GPU). Fixtures are tiny generated WAV files.

#include "api/asset_root.hpp"
#include "api/session.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "app/recent_files.hpp"
#include "audio/audio_file.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/session/operator_session.hpp"
#include "ui/session/session_client.hpp"
#include "ui/session/views.hpp"
#include "ui/studio/overview_model.hpp"
#include "ui/studio/project_controller.hpp"
#include "ui/studio/project_surfaces.hpp"
#include "ui/studio/store.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <imgui_internal.h>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <numbers>
#include <thread>
#include <unistd.h>

using namespace avgen;
using namespace avgen::ui::studio;
using nlohmann::json;
namespace us = avgen::ui::session;
namespace fs = std::filesystem;

namespace {

void writeWav(const fs::path& file, double hz) {
    fs::create_directories(file.parent_path());
    std::vector<float> samples(8000);
    for (std::size_t i = 0; i < samples.size(); ++i) {
        samples[i] = static_cast<float>(0.3 * std::sin(2.0 * std::numbers::pi * hz * static_cast<double>(i) / 8000.0));
    }
    REQUIRE(audio::AudioFile::fromInterleaved(std::move(samples), 1, 8000).writeWav(file).has_value());
}

struct Rig {
    fs::path root = fs::temp_directory_path() / ("avgen-selfc-input-" + std::to_string(::getpid()));
    fs::path projects = root / "Shows";
    fs::path songs = root / "songs"; // outside every project
    app::Engine engine{app::EngineMode::Offline};
    app::EditSystem edits;
    std::unique_ptr<api::LocalHost> host;
    std::unique_ptr<us::OperatorSession> op;
    std::unique_ptr<us::SessionClient> client;
    StudioStore store;
    app::RecentFiles recent{root / "prefs" / "recent.json"};
    std::unique_ptr<ProjectController> controller;

    Rig() {
        fs::remove_all(root);
        edits.attach(&engine);
        host = std::make_unique<api::LocalHost>(engine);
        fs::create_directories(projects);
        fs::create_directories(songs);
        us::OperatorRoots roots;
        roots.readRoots = {root};
        auto made = us::OperatorSession::create(*host, engine, edits, us::operatorSessionOptions(roots));
        REQUIRE(made.has_value());
        op = std::move(*made);
        op->session().pump();
        client = std::make_unique<us::SessionClient>(op->session());
        ProjectHooks hooks;
        hooks.allowFolder = [this](const fs::path& folder) {
            const auto r = op->session().grantWriteRoot(folder);
            return r ? std::string() : r.error().message;
        };
        controller = std::make_unique<ProjectController>(*client, store, recent, std::vector<app::ExampleInfo>{},
                                                         ProjectSettings{root, false}, std::move(hooks));
        service();
    }
    ~Rig() {
        controller.reset();
        client.reset();
        op.reset();
        fs::remove_all(root);
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;

    void service() {
        op->session().pump();
        client->beginFrame();
        const api::CallResult info = op->session().call("session.info", json::object());
        REQUIRE(info.success);
        (void)store.applyInfo(us::parseSessionInfo(info.result));
        controller->service();
    }
    template <typename Pred>
    bool until(Pred done, int maxMs = 20'000) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{maxMs};
        while (!done() && std::chrono::steady_clock::now() < deadline) {
            service();
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        service();
        return done();
    }
};

// A headless ImGui context with docking, drawing Overview each frame.
class Screen {
public:
    explicit Screen(Rig& rig) : rig_(&rig) {
        ctx_ = ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(1280.0f, 900.0f);
        io.IniFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        fontsOk = ui::kit::loadFonts();
    }
    ~Screen() { ImGui::DestroyContext(ctx_); }
    Screen(const Screen&) = delete;
    Screen& operator=(const Screen&) = delete;
    bool fontsOk = false;

    void frame() {
        rig_->service();
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        const ImGuiID dock = ImGui::DockSpaceOverViewport(0, nullptr, ImGuiDockNodeFlags_None);
        SurfaceHost host;
        (void)drawProjectWorkspace(*rig_->controller, rig_->store, ui_, host, ui::shell::WorkspaceId::Overview, dock);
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
    void move(ImVec2 p) {
        ImGui::GetIO().AddMousePosEvent(p.x, p.y);
        frame();
    }
    void click(ImVec2 p) {
        move(p);
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, true);
        frame();
        ImGui::GetIO().AddMouseButtonEvent(ImGuiMouseButton_Left, false);
        frame();
    }
    // The pointer is moved over the Overview window until ImGui says the item `id` is hovered, and left there.
    // {-1, -1} when it is never found: the button is not drawn.
    ImVec2 find(ImGuiID id) {
        ImGuiWindow* w = ImGui::FindWindowByName("Overview###studio-overview");
        if (w == nullptr) {
            return ImVec2(-1.0f, -1.0f);
        }
        const ImVec2 lo = w->Pos;
        const ImVec2 hi(w->Pos.x + w->Size.x, w->Pos.y + w->Size.y);
        for (float y = lo.y + 2.0f; y < hi.y; y += 3.0f) {
            for (float x = lo.x + 2.0f; x < hi.x; x += 6.0f) {
                move(ImVec2(x, y));
                if (ImGui::GetCurrentContext()->HoveredId == id) {
                    return ImVec2(x, y);
                }
            }
        }
        return ImVec2(-1.0f, -1.0f);
    }
    [[nodiscard]] ImGuiID idOf(const char* label) const {
        return ImGui::FindWindowByName("Overview###studio-overview")->GetID(label);
    }
    // The Import button of the row for `path` (drawn under PushID(path)).
    [[nodiscard]] ImGuiID rowImport(const std::string& path) const {
        ImGuiWindow* w = ImGui::FindWindowByName("Overview###studio-overview");
        return ImHashStr("Import", 0, w->GetID(path.c_str()));
    }

private:
    Rig* rig_;
    SurfaceState ui_;
    ImGuiContext* ctx_ = nullptr;
};

} // namespace

TEST_CASE("Overview: a real click on a row's Import, then on Import all, makes the project self-contained",
          "[ui][studio][overview][self-contained][real-input]") {
    Rig rig;
    Screen screen(rig);
    REQUIRE(screen.fontsOk);

    NewProjectRequest r;
    r.name = "Tide";
    r.location = rig.projects;
    REQUIRE(rig.controller->newProject(r));
    REQUIRE(rig.until([&] { return rig.store.session.projectOpen() && !rig.controller->busy(); }));
    const fs::path folder = rig.projects / "Tide";

    // The music and a stem live outside the project, as an example's or a desktop file does.
    writeWav(rig.songs / "Song.wav", 220.0);
    writeWav(rig.songs / "Kick.wav", 60.0);
    REQUIRE(rig.engine.loadAudio(rig.songs / "Song.wav").has_value());
    audio::StemSource stem;
    stem.key = "kick";
    stem.label = "Kick";
    stem.file = rig.songs / "Kick.wav";
    rig.engine.setStems({stem});
    rig.engine.bumpProjectRevision();
    REQUIRE(rig.controller->refreshAssets());
    screen.frames(6);
    REQUIRE(rig.until([&] { return rig.controller->appState().externalCount.value_or(0) == 2; }));
    screen.frames(4);
    CHECK_FALSE(rig.controller->appState().dirty == false); // the setup edits are unsaved work

    SECTION("a click on a row's Import copies that file, rewrites its reference and leaves the original") {
        const std::string kick = (rig.songs / "Kick.wav").string();
        const ImVec2 where = screen.find(screen.rowImport(fs::weakly_canonical(rig.songs / "Kick.wav").string()));
        INFO("Import for " << kick << " was found at " << where.x << "," << where.y);
        REQUIRE(where.x >= 0.0f);
        screen.click(where);
        REQUIRE(rig.until([&] { return rig.engine.stems()[0].source.file.parent_path() == folder / "audio"; }));
        CHECK(fs::exists(folder / "audio" / "Kick.wav"));
        CHECK(fs::exists(rig.songs / "Kick.wav")); // copied, not moved
        CHECK(fs::exists(rig.songs / "Song.wav"));
        CHECK(rig.engine.audioPath().parent_path() == rig.songs); // the music was not asked for
        CHECK(rig.engine.revisions().dirty());                     // an edit, unsaved
    }
    SECTION("a click on Import all copies everything, and the section goes") {
        const ImVec2 where = screen.find(screen.idOf("Import all"));
        INFO("Import all was found at " << where.x << "," << where.y);
        REQUIRE(where.x >= 0.0f);
        screen.click(where);
        REQUIRE(rig.until([&] { return fs::exists(folder / "audio" / "Song.wav") && fs::exists(folder / "audio" / "Kick.wav"); }));
        CHECK(rig.engine.audioPath().parent_path() == folder / "audio");
        CHECK(rig.engine.stems()[0].source.file.parent_path() == folder / "audio");
        CHECK(fs::exists(rig.songs / "Song.wav"));
        CHECK(fs::exists(rig.songs / "Kick.wav"));
        CHECK(rig.engine.revisions().dirty());
        REQUIRE(rig.controller->refreshAssets());
        REQUIRE(rig.until([&] { return rig.controller->appState().externalCount.value_or(1) == 0; }));
        const OverviewModel m = buildOverview(rig.controller->appState(), rig.controller->projectState(), rig.root, false);
        CHECK(m.elsewhere.empty()); // nothing outside: the section does not appear
        screen.frames(4);
        CHECK(screen.find(screen.idOf("Import all")).x < 0.0f);
    }
}
