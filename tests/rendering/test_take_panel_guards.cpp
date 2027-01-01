// A job that finishes while a take is playing waits for the project to be back (ADR-3337): the song's structure in the
// Sequence panel, a generated world in the World Builder panel. Both panels are driven headlessly (no window, no GPU);
// they are here because this is the test binary that links them.

#include "rendering/imgui_errors.hpp"
#include "app/engine.hpp"
#include "app/job_system.hpp"
#include "app/world_builder.hpp"
#include "assets/asset_library.hpp"
#include "audio/audio_file.hpp"
#include "support/synth.hpp"
#include "ui/edit_history.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/sequence_panel.hpp"
#include "ui/world_builder_panel.hpp"
#include "world/world_recipe.hpp"

#include <catch2/catch_test_macros.hpp>

#include <imgui.h>
#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <thread>
#include <vector>

using namespace avgen;

namespace {

// A headless ImGui context, and one frame of the Sequence panel in it.
struct Frames {
    ImGuiContext* context = ImGui::CreateContext();
    Frames() {
        testui::failOnImGuiErrors();
        ImGuiIO& io = ImGui::GetIO();
        io.DisplaySize = ImVec2(1280.0f, 720.0f);
        io.IniFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
        REQUIRE(ui::kit::loadFonts());
    }
    ~Frames() { ImGui::DestroyContext(context); }
    Frames(const Frames&) = delete;
    Frames& operator=(const Frames&) = delete;

    static void draw(ui::SequencePanel& panel, app::Engine& engine) {
        ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
        ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
        ImGui::Begin("Sequence", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize);
        panel.draw(engine);
        ImGui::End();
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
};

// Four eight-second parts, tone and noise in turn, so that there is a structure to find.
void loadSong(app::Engine& engine) {
    constexpr std::uint32_t kRate = 48000;
    std::vector<float> samples;
    for (int part = 0; part < 4; ++part) {
        const auto next = part % 2 == 0 ? testsupport::sine(220.0f, kRate, kRate * 8)
                                        : testsupport::whiteNoise(kRate * 8, 0.8f);
        samples.insert(samples.end(), next.begin(), next.end());
    }
    const std::filesystem::path song = std::filesystem::temp_directory_path() / "avgen-take-panel-guard.wav";
    REQUIRE(audio::AudioFile::fromInterleaved(std::move(samples), 1, kRate).writeWav(song).has_value());
    REQUIRE(engine.loadAudio(song).has_value());
    std::filesystem::remove(song);
}

assets::AssetLibrary library() {
    const auto doc = nlohmann::json::parse(R"({"assets":[
      {"name":"hero","category":"flora","file":"a.glb","visualImportance":0.95,
       "preferredScale":12.0,"material":{"emissive":0.9}},
      {"name":"bush","category":"flora","file":"b.glb","visualImportance":0.3,"preferredScale":2.0},
      {"name":"fern","category":"flora","file":"c.glb","visualImportance":0.15,
       "preferredScale":0.6,"preferredDensity":0.3},
      {"name":"cap","category":"fungi","file":"d.glb","visualImportance":0.4,"preferredScale":0.5,
       "material":{"emissive":0.8}},
      {"name":"rock","category":"rock","file":"e.glb","visualImportance":0.25,"preferredScale":3.0}
    ]})");
    auto lib = assets::AssetLibrary::fromJson(doc, "/tmp/lib");
    REQUIRE(lib.has_value());
    return std::move(*lib);
}

world::WorldRecipe recipe() {
    const auto doc = nlohmann::json::parse(R"({
      "world":"valley","seed":7,"extent":320.0,
      "composition":{"foreground":0.9,"midground":0.7,"background":0.5,"negative_space":0.4,
                     "focalStrength":0.9},
      "ecology":{"flora":0.9,"fungi":0.6,"rock":0.4}})");
    auto r = world::WorldRecipe::fromJson(doc);
    REQUIRE(r.has_value());
    return *r;
}
} // namespace

TEST_CASE("The Sequence panel starts no song analysis while a take is playing", "[ui][take]") {
    Frames frames;
    app::Engine engine{app::EngineMode::Offline};
    loadSong(engine);
    ui::SequencePanel panel; // no job system: an analysis that starts is applied in the same frame
    engine.setTakeReplaying(true);
    Frames::draw(panel, engine);
    CHECK_FALSE(panel.analyzing()); // not even started
    CHECK(engine.sequence().sectionTimeline.sections.empty());

    engine.setTakeReplaying(false);
    Frames::draw(panel, engine);
    CHECK_FALSE(engine.sequence().sectionTimeline.sections.empty());
}

TEST_CASE("A song analysis that finishes while a take is playing waits for the project", "[ui][take]") {
    Frames frames;
    app::Engine engine{app::EngineMode::Offline};
    loadSong(engine);
    app::JobSystem jobs(1);
    ui::SequencePanel panel;
    panel.jobs = &jobs;
    Frames::draw(panel, engine);
    REQUIRE(panel.analyzing());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!jobs.idle() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(jobs.idle());

    engine.setTakeReplaying(true);
    Frames::draw(panel, engine);
    CHECK(panel.analyzing());
    CHECK(engine.sequence().sectionTimeline.sections.empty());

    engine.setTakeReplaying(false);
    Frames::draw(panel, engine);
    CHECK_FALSE(panel.analyzing());
    CHECK_FALSE(engine.sequence().sectionTimeline.sections.empty());
}

TEST_CASE("A world that finishes while a take is playing waits for the project", "[ui][take]") {
    app::Engine engine{app::EngineMode::Offline};
    engine.newComposition();
    app::JobSystem jobs(1);
    app::WorldBuilder builder(jobs);
    ui::WorldBuilderPanel panel;
    ui::EditHistory history;
    const auto id = builder.generate(recipe(), library());
    REQUIRE(jobs.waitFor(id, std::chrono::seconds(10)));
    const auto terrains = [&] {
        int n = 0;
        for (const auto& node : engine.composition()->nodes()) {
            n += node && node->kind == scene::NodeKind::Terrain ? 1 : 0;
        }
        return n;
    };

    engine.setTakeReplaying(true);
    panel.applyFinished(engine, builder, history);
    CHECK(terrains() == 0);
    CHECK_FALSE(panel.lastWorld.has_value());

    engine.setTakeReplaying(false);
    panel.applyFinished(engine, builder, history);
    CHECK(terrains() == 1);
    CHECK(panel.lastWorld.has_value());
}
