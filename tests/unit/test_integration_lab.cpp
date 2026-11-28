// ADR-2230: the Integration Lab's e01, "crowd in light" -- the combined environment, before volumetric lighting lands.
//
// What a CPU test can hold: the committed JSON is build.py's output; the project loads with every route and every
// track bound (a misnamed parameter path is a silent no-op otherwise -- the light that never pulses, the camera that
// never travels); the content is what the cases describe; and the case file names cameras the fixture has. The
// pictures and the path parity are the GPU suite's (tests/rendering/test_headless_paths_gpu.cpp).

#include "app/engine.hpp"
#include "app/render_settings.hpp"
#include "labs/case.hpp"
#include "scene/composition.hpp"
#include "support/generated_input.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>

using namespace avgen;
namespace fs = std::filesystem;

namespace {
const fs::path kLab = fs::path(AVGEN_SOURCE_DIR) / "examples/labs/integration";
const fs::path kProject = kLab / "e01-crowd-in-light.json";
} // namespace

TEST_CASE("integration lab: the committed environments are build.py's output", "[labs][integration][adr2230]") {
    const std::string cmd = "python3 \"" + (kLab / "build.py").string() + "\" --check > /dev/null 2>&1";
    CHECK(std::system(cmd.c_str()) == 0);
}

TEST_CASE("integration lab: e01 loads with every route and track bound, and holds what its cases describe",
          "[labs][integration][adr2230]") {
    app::Engine engine(app::EngineMode::Offline);
    const auto loaded = engine.loadProject(kProject);
    INFO((loaded ? std::string() : loaded.error().message));
    REQUIRE(loaded.has_value());
    REQUIRE(engine.composition() != nullptr);
    for (const std::string& w : engine.projectWarnings()) {
        INFO(w);
        // The audio is generated and may be absent here; nothing else may warn.
        if (w.find("lab-groove-120.wav") != std::string::npos) {
            continue;
        }
        CHECK(w.find("bound") == std::string::npos);
        CHECK(w.find("unknown") == std::string::npos);
    }
    // The parameters the routes and tracks write exist: the one place a path typo would hide.
    for (const char* p : {"lights/spot-a/intensity", "lights/spot-d/position", "scene/volumeDensity",
                          "cameras/camjourney/position", "cameras/camjourney/target"}) {
        INFO(p);
        CHECK(engine.params().find(p) != nullptr);
    }
    const scene::Scene& sc = engine.composition()->scene();
    int spots = 0;
    int directional = 0;
    for (const auto& l : sc.lights) {
        spots += l.type == scene::PunctualLight::Type::Spot ? 1 : 0;
        directional += l.type == scene::PunctualLight::Type::Directional ? 1 : 0;
    }
    CHECK(spots == 4);
    CHECK(directional >= 1);
    const auto names = engine.cameraNames();
    for (const char* cam : {"cam-overview", "cam-gate", "cam-perf", "cam-journey"}) {
        INFO(cam);
        CHECK(std::find(names.begin(), names.end(), cam) != names.end());
    }
}

TEST_CASE("integration lab: every case names a fixture camera, and the blocked ones say what they wait for",
          "[labs][integration][adr2230]") {
    const auto cases = labs::loadCases(kLab / "cases.json");
    INFO((cases ? std::string() : cases.error().message));
    REQUIRE(cases.has_value());
    std::set<int> numbers;
    int blocked = 0;
    for (const labs::LabCase& c : *cases) {
        INFO("case " << c.number);
        numbers.insert(c.number);
        CHECK(!c.cameraName.empty());
        blocked += c.runnable() ? 0 : 1;
    }
    CHECK(numbers == std::set<int>{101, 102, 103, 104, 105, 106, 107, 108});
    CHECK(blocked == 3); // 105 (a routable crowd parameter), 107 (the Draft view), 108 (shadowed local-light scattering)
}

TEST_CASE("integration lab: with the groove present, the project hears it", "[labs][integration][adr2230][generated]") {
    AVGEN_REQUIRE_GENERATED(testsupport::generatedInput("assets/audio/lab-groove-120.wav"),
                            "python3 tools/make_test_audio.py assets/audio/lab-groove-120.wav --seconds 60");
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadProject(kProject).has_value());
    CHECK(engine.hasAudio());
    CHECK(engine.durationSeconds() >= 40.0);
}

TEST_CASE("generated inputs: Neon Dreams, where it exists, loads offline with its scene and its cameras",
          "[neon][generated][adr2234]") {
    // The [neon] tag's first user, and its control: on a machine without the cast this skips with the recipe, and a run
    // in which it skipped did not check Neon Dreams.
    AVGEN_REQUIRE_NEON_DREAMS();
    app::Engine engine(app::EngineMode::Offline);
    const auto loaded = engine.loadProject(testsupport::generatedInput("examples/neon-dreams/scene/neon-dreams.json"));
    INFO((loaded ? std::string() : loaded.error().message));
    REQUIRE(loaded.has_value());
    CHECK(engine.requireProjectScene().has_value());
    REQUIRE(engine.composition() != nullptr);
    CHECK_FALSE(engine.cameraNames().empty());
}

TEST_CASE("integration lab: e01 references only tracked CC0 assets, never the commercial cast",
          "[labs][integration][adr2230]") {
    // The repository is public and the aliens in assets/aliens are commercial (never committed). e01's characters are
    // the CC0 stylized alien in assets/imported (duendeds, CC0 1.0; assets/imported/ATTRIBUTION.md), which is tracked.
    std::ifstream in(kLab / "e01-crowd-in-light.scene.json");
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    REQUIRE_FALSE(text.empty());
    CHECK(text.find("assets/aliens") == std::string::npos);
    CHECK(text.find("_thirdparty") == std::string::npos);
    CHECK(text.find("musicians") == std::string::npos);
    std::size_t refs = 0;
    for (std::size_t at = text.find(".gltf\""); at != std::string::npos; at = text.find(".gltf\"", at + 1)) {
        const std::size_t open = text.rfind('"', at - 1);
        const std::string ref = text.substr(open + 1, at + 5 - open - 1);
        INFO(ref);
        CHECK(ref == "../../../assets/imported/alien.gltf");
        ++refs;
    }
    CHECK(refs == 32); // the control: the scan saw the characters it is about
}
