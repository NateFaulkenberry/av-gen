// ADR-3500: a project that came from someone else is held to what it came with -- its own folder, shaders that pass the
// check, and nothing sent over the network until the person says so. A project that is the person's own opens as ever.
//
// Every project here is made up by the test, in the system's temporary folder. No shader is run: the refusal is the
// check's, on the CPU.

#include "app/engine.hpp"
#include "assets/image.hpp"
#include "audio/audio_file.hpp"
#include "scene/composition.hpp"
#include "support/synth.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

// <top>/arrived is the folder the project came in; <top>/private is the rest of this Mac.
struct Places {
    fs::path top;
    fs::path in;
    fs::path out;
    explicit Places(const std::string& name)
        : top(fs::temp_directory_path() / ("avgen_elsewhere_" + name + "_" + std::to_string(::getpid()))) {
        fs::remove_all(top);
        in = top / "arrived";
        out = top / "private";
        fs::create_directories(in);
        fs::create_directories(out);
    }
    ~Places() {
        std::error_code ec;
        fs::remove_all(top, ec);
    }
    Places(const Places&) = delete;
    Places& operator=(const Places&) = delete;
};

// The mark an export for sharing leaves in the document.
json elsewhere(json doc) {
    doc["format"] = "avgen-project";
    doc["version"] = 4;
    doc["arrived"] = {{"from", "elsewhere"}, {"id", "11111111-2222-3333-4444-555555555555"}};
    return doc;
}

json own(json doc) {
    doc["format"] = "avgen-project";
    doc["version"] = 4;
    return doc;
}

fs::path write(const fs::path& file, const json& doc) {
    fs::create_directories(file.parent_path());
    std::ofstream(file) << doc.dump(2);
    return file;
}

void wav(const fs::path& file) {
    constexpr std::uint32_t rate = 48000;
    auto f = audio::AudioFile::fromInterleaved(testsupport::interleave(testsupport::sine(200.0f, rate, rate / 4, 0.5f), 2), 2, rate);
    REQUIRE(f.writeWav(file).has_value());
}

// A `loop` has no bound the check can read. It ends after one turn all the same, so this is harmless even if run.
constexpr const char* kUnbounded = R"(/*{
"INPUTS": []}*/
fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {
    var n = 0;
    loop { n = n + 1; if (n > 0) { break; } }
    return vec4<f32>(uv, f32(n), 1.0);
}
)";
constexpr const char* kPlain = R"(/*{
"INPUTS": []}*/
fn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> { return vec4<f32>(uv, 0.0, 1.0); }
)";

const app::Engine::UnresolvedReference* unresolved(const std::vector<app::Engine::UnresolvedReference>& list,
                                                   const std::string& pointer) {
    const auto it = std::find_if(list.begin(), list.end(), [&](const auto& r) { return r.pointer == pointer; });
    return it == list.end() ? nullptr : &*it;
}

} // namespace

TEST_CASE("Gap 1: a shader that came with a project is checked before it is installed", "[integration][project][adr3500]") {
    const Places p("shader");
    std::ofstream(p.in / "bad.wgsl") << kUnbounded;
    std::ofstream(p.in / "good.wgsl") << kPlain;
    const json shaders = json::array({{{"path", "bad.wgsl"}, {"stage", "background"}}, {{"path", "good.wgsl"}, {"stage", "background"}}});

    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadProject(write(p.in / "mine.json", own({{"shaders", shaders}}))).has_value());
    CHECK(engine.shaderLayers().layers().size() == 2); // the person's own: as ever

    REQUIRE(engine.loadProject(write(p.in / "p.json", elsewhere({{"shaders", shaders}}))).has_value());
    REQUIRE(engine.shaderLayers().layers().size() == 1);
    CHECK(engine.shaderLayers().layers().front()->path.filename() == "good.wgsl");
    const auto list = engine.unresolvedReferences();
    REQUIRE(unresolved(list, "/shaders/0/path") != nullptr);
    CHECK(unresolved(list, "/shaders/0/path")->path == "bad.wgsl");
    // Kept for every save: refusing is not deleting.
    CHECK(engine.projectDocument(p.in / "p.json")["shaders"].size() == 2);
}

TEST_CASE("Gap 2: a project from elsewhere reads no file outside the folder it came in", "[integration][project][adr3500]") {
    const Places p("outside");
    wav(p.out / "song.wav");
    const std::string absolute = (p.out / "song.wav").string();
    fs::create_symlink(p.out / "song.wav", p.in / "link.wav");

    for (const std::string& written : {absolute, std::string("../private/song.wav"), std::string("link.wav")}) {
        CAPTURE(written);
        app::Engine mine(app::EngineMode::Offline);
        REQUIRE(mine.loadProject(write(p.in / "mine.json", own({{"assets", {{"audio", written}}}}))).has_value());
        CHECK(mine.hasAudio());
        CHECK(mine.unresolvedReferences().empty());

        app::Engine engine(app::EngineMode::Offline);
        REQUIRE(engine.loadProject(write(p.in / "p.json", elsewhere({{"assets", {{"audio", written}}}}))).has_value());
        CHECK_FALSE(engine.hasAudio());
        const auto list = engine.unresolvedReferences();
        REQUIRE(unresolved(list, "/assets/audio") != nullptr);
        CHECK(unresolved(list, "/assets/audio")->path == written);
        CHECK(engine.projectDocument(p.in / "p.json")["assets"]["audio"] == json(written));
    }
}

TEST_CASE("Gap 2: a scene file and a model cannot reach outside either", "[integration][project][adr3500]") {
    const Places p("nested");
    // A one-triangle model whose numbers and picture are beside it, or outside.
    std::string bytes(36, '\0');
    const float corners[9] = {0, 0, 0, 1, 0, 0, 0, 1, 0};
    std::memcpy(bytes.data(), corners, sizeof corners);
    for (const fs::path& dir : {p.in, p.out}) {
        std::ofstream(dir / "tri.bin", std::ios::binary) << bytes;
    }
    const auto model = [](const std::string& uri) {
        return json{{"asset", {{"version", "2.0"}}},
                    {"buffers", json::array({{{"uri", uri}, {"byteLength", 36}}})},
                    {"bufferViews", json::array({{{"buffer", 0}, {"byteLength", 36}}})},
                    {"accessors", json::array({{{"bufferView", 0}, {"componentType", 5126}, {"count", 3}, {"type", "VEC3"},
                                                {"min", {0, 0, 0}}, {"max", {1, 1, 0}}}})},
                    {"meshes", json::array({{{"primitives", json::array({{{"attributes", {{"POSITION", 0}}}}})}}})},
                    {"nodes", json::array({{{"mesh", 0}}})},
                    {"scenes", json::array({{{"nodes", {0}}}})},
                    {"scene", 0}};
    };
    write(p.in / "inside.gltf", model("tri.bin"));
    write(p.in / "reaches.gltf", model("../private/tri.bin"));
    write(p.out / "outside.gltf", model("tri.bin"));
    write(p.in / "w.scene.json",
          {{"format", "avgen-scene"},
           {"version", 1},
           {"nodes", json::array({{{"name", "inside"}, {"kind", "gltf"}, {"asset", "inside.gltf"}},
                                  {{"name", "reaches"}, {"kind", "gltf"}, {"asset", "reaches.gltf"}},
                                  {{"name", "outside"}, {"kind", "gltf"}, {"asset", "../private/outside.gltf"}}})}});
    const json assets = {{"scene", {{"kind", "composition"}, {"path", "w.scene.json"}}}};

    app::Engine mine(app::EngineMode::Offline);
    REQUIRE(mine.loadProject(write(p.in / "mine.json", own({{"assets", assets}}))).has_value());
    CHECK(mine.assets().sceneCount() == 3);

    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadProject(write(p.in / "p.json", elsewhere({{"assets", assets}}))).has_value());
    CHECK(engine.assets().sceneCount() == 1);
    CHECK_FALSE(engine.assets().loadScene(p.in / "reaches.gltf").has_value());
    CHECK_FALSE(engine.assets().loadScene(p.out / "outside.gltf").has_value());
    REQUIRE(engine.composition() != nullptr);
    CHECK(engine.composition()->nodes().size() == 3); // the nodes stay, as with a file that is missing
}

TEST_CASE("Gap 3: a project from elsewhere sends nothing until the person turns it on", "[integration][project][adr3500]") {
    const Places p("sending");
    const json control = {{"osc", {{"feedback", true}, {"feedbackHost", "127.0.0.1"}, {"feedbackPort", 9}}}};
    app::Engine mine(app::EngineMode::Offline);
    mine.control().setLiveOsc(true);
    REQUIRE(mine.loadProject(write(p.in / "mine.json", own({{"control", control}}))).has_value());
    CHECK(mine.control().status().feedbackOpen);

    app::Engine engine(app::EngineMode::Offline);
    engine.control().setLiveOsc(true);
    REQUIRE(engine.loadProject(write(p.in / "p.json", elsewhere({{"control", control}}))).has_value());
    CHECK_FALSE(engine.control().status().feedbackOpen);
    CHECK(engine.control().map().feedbackHost == "127.0.0.1"); // still there to be turned on
}
