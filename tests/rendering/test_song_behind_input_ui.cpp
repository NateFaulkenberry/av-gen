// The project's song in Inspect: shown by name in the Stems tab's "Main track" and in Assets, also while a live input
// has set it aside, and removable as one undoable step. Driven by real ImGui mouse events through the real
// `InspectWorkspace`, `InspectEditor`, operator session and engine. The player is `Pulled` and the input synthetic: no
// device is opened. Headless ImGui, no GPU.

#include "rendering/imgui_errors.hpp"
#include "api/session.hpp"
#include "api/view_host.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "audio/audio_file.hpp"
#include "audio/synthetic_capture.hpp"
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
#include <cmath>
#include <filesystem>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace avgen;
using nlohmann::json;
namespace us = avgen::ui::session;
namespace fs = std::filesystem;
namespace e2e = avgen::ui::e2e;

namespace {

fs::path writeSong(const fs::path& path) {
    std::vector<float> mono(48000);
    for (std::size_t i = 0; i < mono.size(); ++i) {
        mono[i] = 0.4f * static_cast<float>(std::sin(0.03 * static_cast<double>(i)));
    }
    REQUIRE(audio::AudioFile::fromInterleaved(std::move(mono), 1, 48000).writeWav(path).has_value());
    return path;
}

// A Live engine with a project open, Inspect drawn as Studio draws it.
struct Rig {
    fs::path home = fs::temp_directory_path() / ("avgen-song-ui-" + std::to_string(::getpid()));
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
        engine.setAudioPlayer(std::make_unique<audio::AudioPlayer>(audio::AudioPlayer::Output::Pulled));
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
        testui::failOnImGuiErrors();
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

    // A song in the project's own audio folder, as an import leaves it.
    void addSong() {
        fs::create_directories(home / "show" / "audio");
        REQUIRE(engine.loadAudio(writeSong(home / "show" / "audio" / "night-song.wav")).has_value());
    }
    void openInput() {
        audio::SyntheticCaptureConfig config;
        config.realtime = false;
        REQUIRE(engine.useAudioInputBackend(std::make_unique<audio::SyntheticCapture>(config)).has_value());
    }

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
    bool shows(const std::string& words) {
        return until([&] { return text.find(words) != std::string::npos; }, 200);
    }
    bool ready(ui::inspect::InspectWorkspace::Bottom tab) {
        if (!until([&] { return store.session.projectOpen(); })) {
            return false;
        }
        (void)store.setWorkspace(ui::shell::WorkspaceId::Inspect);
        frames(30);
        inspect->showBottom(tab);
        frames(30);
        return true;
    }
    bool click(const std::string& window, const std::string& label) {
        e2e::Query q;
        q.window = window;
        q.label = label;
        q.exact = true;
        const e2e::Item* item = nullptr;
        if (!until([&] { return (item = e2e::ItemRegistry::get().find(q)) != nullptr; }, 200)) {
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

constexpr const char* kStems = "###inspect.stems";
using Bottom = ui::inspect::InspectWorkspace::Bottom;

} // namespace

TEST_CASE("Inspect: Remove main track removes the song as one undoable step", "[ui][inspect][song][live-input]") {
    for (const bool live : {false, true}) {
        INFO("live input " << live);
        Rig rig;
        rig.addSong();
        if (live) {
            rig.openInput();
        }
        REQUIRE(rig.ready(Bottom::Stems));
        CHECK(rig.shows("night-song.wav"));
        CHECK((rig.text.find("not in use") != std::string::npos) == live);
        const std::size_t before = rig.edits.history().undoSize();
        REQUIRE(rig.click(kStems, "Remove main track"));
        CHECK(rig.until([&] { return rig.engine.audioClips().empty(); }));
        CHECK_FALSE(rig.engine.songSetAside());
        CHECK_FALSE(rig.engine.hasAudio());
        CHECK(rig.edits.history().undoSize() == before + 1);
        REQUIRE(rig.edits.execute(app::EditAction::Undo, rig.engine));
        CHECK(rig.engine.audioClips().size() == 1);
        CHECK(rig.engine.songSetAside() == live);
        CHECK(rig.engine.hasAudio() == !live);
    }
}

TEST_CASE("Inspect: the Main track follows a live input opened and closed while it is shown",
          "[ui][inspect][song][live-input]") {
    Rig rig;
    rig.addSong();
    REQUIRE(rig.ready(Bottom::Stems));
    CHECK(rig.shows("night-song.wav"));
    CHECK(rig.text.find("not in use") == std::string::npos);
    rig.openInput();
    CHECK(rig.shows("not in use"));
    rig.engine.stopAudioInput();
    CHECK(rig.until([&] { return rig.text.find("not in use") == std::string::npos; }, 200));
    CHECK(rig.text.find("night-song.wav") != std::string::npos);
}

TEST_CASE("Inspect: Remove main track is shown and does nothing without a song", "[ui][inspect][song]") {
    Rig rig;
    REQUIRE(rig.ready(Bottom::Stems));
    const std::size_t before = rig.edits.history().undoSize();
    REQUIRE(rig.click(kStems, "Remove main track"));
    CHECK(rig.edits.history().undoSize() == before);
}

TEST_CASE("Inspect: Assets shows the project's song, also while a live input sets it aside",
          "[ui][inspect][song][live-input]") {
    // In the project's audio/ folder the file listing may reach it (a row of its own kind); from anywhere the listing
    // does not reach, the song has a row of its own.
    for (const bool listed : {true, false}) {
        INFO("in a listed folder " << listed);
        Rig rig;
        const fs::path outside = fs::temp_directory_path() / ("avgen-song-ui-out-" + std::to_string(::getpid()));
        fs::create_directories(outside);
        if (listed) {
            rig.addSong();
        } else {
            REQUIRE(rig.engine.loadAudio(writeSong(outside / "night-song.wav")).has_value());
        }
        REQUIRE(rig.ready(Bottom::Assets));
        CHECK(rig.shows(listed ? "night-song" : "night-song.wav"));
        CHECK(rig.text.find("Not in use") == std::string::npos);
        rig.openInput();
        CHECK(rig.shows("Not in use"));
        CHECK(rig.text.find("night-song") != std::string::npos);
        std::error_code ec;
        fs::remove_all(outside, ec);
    }
}
