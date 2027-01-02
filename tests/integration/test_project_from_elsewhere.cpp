// ADR-3500: a project that came from someone else is held to what it came with -- its own folder, shaders that pass the
// check, and nothing sent over the network until the person says so. A project that is the person's own opens as ever.
//
// Every project here is made up by the test, in the system's temporary folder. No shader is run: the refusal is the
// check's, on the CPU.

#include "app/engine.hpp"
#include "app/project_arrival.hpp"
#include "app/project_prepare.hpp"
#include "assets/image.hpp"
#include "audio/audio_file.hpp"
#include "core/file_fence.hpp"
#include "scene/composition.hpp"
#include "support/synth.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <fmt/format.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/xattr.h>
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
    write(p.out / "world.scene.json", {{"format", "avgen-scene"}, {"version", 1}, {"nodes", json::array()}});
    write(p.in / "w.scene.json",
          {{"format", "avgen-scene"},
           {"version", 1},
           {"nodes", json::array({{{"name", "inside"}, {"kind", "gltf"}, {"asset", "inside.gltf"}},
                                  {{"name", "reaches"}, {"kind", "gltf"}, {"asset", "reaches.gltf"}},
                                  {{"name", "outside"}, {"kind", "gltf"}, {"asset", "../private/outside.gltf"}},
                                  {{"name", "world"}, {"kind", "scene"}, {"asset", "../private/world.scene.json"}}})}});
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
    CHECK(mine.composition()->nodes().size() == 4);
    CHECK(engine.composition()->nodes().size() == 1);
    // As with files that are missing, the rest is drawn and a save keeps what was left out as it was written.
    const json saved = engine.composition()->toJson();
    REQUIRE(saved["nodes"].size() == 4);
    CHECK(saved.dump().find("../private/outside.gltf") != std::string::npos);
    CHECK(saved.dump().find("../private/world.scene.json") != std::string::npos);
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

    // A save keeps what the project asked for, so the next open asks again and does not lose it.
    REQUIRE(engine.saveProject(p.in / "p.json").has_value());
    CHECK(json::parse(std::ifstream(p.in / "p.json"))["control"]["osc"]["feedback"] == true);
    app::Engine again(app::EngineMode::Offline);
    again.control().setLiveOsc(true);
    REQUIRE(again.loadProject(p.in / "p.json").has_value());
    CHECK_FALSE(again.control().status().feedbackOpen);
    CHECK(std::ranges::any_of(again.leftOut(), [](const auto& l) { return l.kind == "sending"; }));
}

// ---- how it is told ------------------------------------------------------------------------------------------------

namespace {

// This Mac's record, in the test's own folder; none again when the test ends.
struct Record {
    explicit Record(const Places& p) { app::arrival::setRecordFile(p.top / "prefs" / "arrived.json"); }
    ~Record() { app::arrival::setRecordFile({}); }
    Record(const Record&) = delete;
    Record& operator=(const Record&) = delete;
};

void markDownloaded(const fs::path& file, const char* flags, std::int64_t when) {
    const std::string value = fmt::format("{};{:x};Test;", flags, when);
    REQUIRE(::setxattr(file.c_str(), "com.apple.quarantine", value.data(), value.size(), 0, 0) == 0);
}

std::int64_t now() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

bool hasAudio(const fs::path& project) {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadProject(project).has_value());
    return engine.hasAudio();
}

} // namespace

TEST_CASE("The macOS mark is read as macOS writes it", "[integration][project][adr3500]") {
    using app::arrival::readMark;
    REQUIRE(readMark("0083;5f1e2d3c;Safari;6A1B").has_value());
    CHECK(readMark("0083;5f1e2d3c;Safari;6A1B")->downloaded);
    CHECK(readMark("0083;5f1e2d3c;Safari;6A1B")->when == 0x5f1e2d3c);
    CHECK(readMark("01c1;5f1e2d3c;Chrome;")->downloaded);
    CHECK_FALSE(readMark("0082;5f1e2d3c;TextEdit;")->downloaded); // an editor wrote it, nothing was downloaded
    for (const char* bad : {"", ";", "0083", "zz;5f1e2d3c", "0083;", "0083;xyz;Safari"}) {
        CAPTURE(bad);
        CHECK_FALSE(readMark(bad).has_value());
    }
}

TEST_CASE("The macOS mark counts from the first start of a version that looks for it", "[integration][project][adr3500]") {
    const Places p("since");
    wav(p.out / "song.wav");
    const fs::path project = write(p.in / "p.json", own({{"assets", {{"audio", "../private/song.wav"}}}}));

    markDownloaded(project, "0083", now() + 60);
    CHECK(hasAudio(project)); // nobody started counting
    const Record record(p);
    CHECK(hasAudio(project)); // still nobody
    app::arrival::startCounting();
    CHECK_FALSE(hasAudio(project)); // arrived after
    markDownloaded(project, "0083", now() - 3600);
    CHECK(hasAudio(project)); // it was here before
    markDownloaded(project, "0082", now() + 60);
    CHECK(hasAudio(project)); // not a download
}

TEST_CASE("What came together may use all of it", "[integration][project][adr3500]") {
    const Places p("together");
    const Record record(p);
    app::arrival::startCounting();
    fs::create_directories(p.in / "shared");
    wav(p.in / "shared" / "song.wav");
    const fs::path project = write(p.in / "show" / "p.json", own({{"assets", {{"audio", "../shared/song.wav"}}}}));
    markDownloaded(project, "0083", now() + 60);
    CHECK_FALSE(hasAudio(project)); // only the project file is known to have come
    for (const fs::path& folder : {p.in / "show", p.in}) {
        markDownloaded(folder, "0083", now() + 60);
    }
    CHECK(hasAudio(project));
}

// ---- what follows from it ------------------------------------------------------------------------------------------

TEST_CASE("A project from elsewhere stays one through a save, and what the person adds is theirs", "[integration][project][adr3500]") {
    const Places p("saved");
    const Record record(p);
    wav(p.out / "secret.wav");
    wav(p.out / "mine.wav");
    std::ofstream(p.out / "mine.wgsl") << kUnbounded;
    const fs::path project = write(p.in / "p.json", elsewhere({{"assets", {{"audioClips", json::array({{{"file", "../private/secret.wav"}, {"start", 0.0}}})}}}}));
    {
        app::Engine engine(app::EngineMode::Offline);
        REQUIRE(engine.loadProject(project).has_value());
        CHECK(engine.arrivedFromElsewhere());
        REQUIRE(engine.leftOut().size() == 1);
        CHECK(engine.leftOut().front().name == "secret.wav");
        // The person's own doing, in this session: as in any project.
        REQUIRE(engine.loadAudio(p.out / "mine.wav").has_value());
        REQUIRE(engine.shaderLayers().add(p.out / "mine.wgsl", shaders::LayerStage::Background, "").has_value());
        // A copy read back in, as a take and a render do: the same session, with the same files.
        fs::create_directories(p.top / "scratch");
        REQUIRE(engine.writeProjectCopy(p.top / "scratch" / "copy.json").has_value());
        REQUIRE(engine.loadProject(p.top / "scratch" / "copy.json").has_value());
        engine.adoptRecovered(project);
        CHECK(engine.hasAudio());
        CHECK(engine.shaderLayers().layers().size() == 1);
        REQUIRE(engine.saveProject(project).has_value());
    }
    std::ifstream in(project);
    const json saved = json::parse(in);
    CHECK(saved["arrived"] == json({{"from", "elsewhere"}, {"id", "11111111-2222-3333-4444-555555555555"}}));
    {
        app::Engine engine(app::EngineMode::Offline);
        REQUIRE(engine.loadProject(project).has_value());
        CHECK(engine.arrivedFromElsewhere());
        CHECK(engine.hasAudio());
        CHECK(engine.shaderLayers().layers().size() == 1);
        CHECK(engine.leftOut().empty());
        CHECK_FALSE(engine.loadAudio(p.out / "nothing.wav").has_value());
    }
    // The same document in another folder is another project: nothing that was allowed here is allowed there.
    fs::create_directories(p.top / "arrived2");
    fs::copy_file(project, p.top / "arrived2" / "p.json");
    CHECK_FALSE(hasAudio(p.top / "arrived2" / "p.json"));
}

TEST_CASE("Allowing what was left out puts it in place, and is remembered", "[integration][project][adr3500]") {
    const Places p("allow");
    const Record record(p);
    wav(p.out / "song.wav");
    std::ofstream(p.in / "bad.wgsl") << kUnbounded;
    const fs::path project = write(
        p.in / "p.json",
        elsewhere({{"assets", {{"audio", "../private/song.wav"}}},
                   {"shaders", json::array({{{"path", "bad.wgsl"}, {"stage", "background"}}})},
                   {"control", {{"osc", {{"feedback", true}, {"feedbackHost", "127.0.0.1"}, {"feedbackPort", 9}}}}}}));
    {
        app::Engine engine(app::EngineMode::Offline);
        engine.control().setLiveOsc(true);
        REQUIRE(engine.loadProject(project).has_value());
        REQUIRE(engine.leftOut().size() == 3);
        CHECK(engine.leftOut()[2].name == "127.0.0.1:9");
        const fs::path scratch = p.top / "scratch" / "copy.json";
        fs::create_directories(scratch.parent_path());
        REQUIRE(engine.allowLeftOut("file", scratch).has_value());
        CHECK(engine.leftOut().size() == 2); // the other two are still held
        CHECK(engine.hasAudio());
        CHECK(engine.shaderLayers().layers().empty());
        CHECK_FALSE(engine.control().status().feedbackOpen);
        REQUIRE(engine.allowLeftOut("sending", scratch).has_value());
        REQUIRE(engine.allowLeftOut("shader", scratch).has_value());
        CHECK(engine.leftOut().empty());
        CHECK(engine.hasAudio());
        CHECK(engine.shaderLayers().layers().size() == 1);
        CHECK(engine.control().status().feedbackOpen);
        CHECK(engine.projectPath() == project);
    }
    app::Engine engine(app::EngineMode::Offline);
    engine.control().setLiveOsc(true);
    REQUIRE(engine.loadProject(project).has_value());
    CHECK(engine.leftOut().empty());
    CHECK(engine.hasAudio());
    CHECK(engine.control().status().feedbackOpen);
    // The shader was allowed as it is, not whatever that file becomes.
    std::ofstream(p.in / "bad.wgsl", std::ios::app) << "// changed\n";
    REQUIRE(engine.loadProject(project).has_value());
    CHECK(engine.shaderLayers().layers().empty());
}

TEST_CASE("A copy from another process of this program is the same project; one that only says so is not", "[integration][project][adr3500]") {
    const Places p("copies");
    const Record record(p);
    wav(p.in / "inside.wav");
    wav(p.out / "secret.wav");
    const fs::path project = write(p.in / "p.json", elsewhere({{"assets", {{"audio", "inside.wav"},
                                                                          {"environment", "../private/secret.wav"}}}}));
    const fs::path copy = p.top / "scratch" / "copy.json";
    fs::create_directories(copy.parent_path());
    {
        app::Engine engine(app::EngineMode::Offline);
        REQUIRE(engine.loadProject(project).has_value());
        REQUIRE(engine.writeProjectCopy(copy).has_value());
    } // gone, as another process is not this one: only the record knows the session
    {
        app::Engine render(app::EngineMode::Offline);
        REQUIRE(render.loadProject(copy).has_value());
        CHECK(render.hasAudio());
        CHECK_FALSE(render.assets().loadImage(p.out / "secret.wav", false).has_value());
        CHECK(fence::refused(p.out / "secret.wav"));
    }
    CHECK_FALSE(fence::any()); // nothing is left of it when nobody has it open
    std::ifstream in(copy);
    json forged = json::parse(in);
    forged["arrived"]["session"] = "00000000000000000000000000000000";
    write(copy, forged);
    CHECK_FALSE(hasAudio(copy));
}

TEST_CASE("The background open holds a project to the same", "[integration][project][adr3500]") {
    const Places p("prepared");
    wav(p.out / "song.wav");
    const fs::path project = write(p.in / "p.json", elsewhere({{"assets", {{"audio", "../private/song.wav"}}}}));
    const std::atomic<bool> cancel{false};
    auto prepared = app::prepareProject(project, cancel, {});
    REQUIRE(prepared.arrival != nullptr);
    CHECK(prepared.done.empty()); // no song was decoded
    app::Engine engine(app::EngineMode::Offline);
    engine.adoptPrepared(std::move(prepared));
    REQUIRE(engine.loadProject(project).has_value());
    CHECK_FALSE(engine.hasAudio());
    CHECK(engine.leftOut().size() == 1);

    wav(p.in / "song.wav");
    const fs::path mine = write(p.in / "mine.json", own({{"assets", {{"audio", "../private/song.wav"}}}}));
    CHECK(app::prepareProject(mine, cancel, {}).arrival == nullptr);
    engine.newProject();
    CHECK_FALSE(engine.arrivedFromElsewhere());
    REQUIRE(engine.loadProject(mine).has_value());
    CHECK(engine.hasAudio());
    CHECK_FALSE(fence::any());
}

TEST_CASE("A person's own project opened after one from elsewhere has every file it names", "[integration][project][adr3500]") {
    const Places p("after");
    const Record record(p);
    wav(p.out / "song.wav");
    const fs::path held = write(p.in / "p.json", elsewhere({{"assets", {{"audio", "../private/song.wav"}}}}));
    const fs::path mine = write(p.top / "mine" / "mine.json", own({{"assets", {{"audio", "../private/song.wav"}}}}));
    const std::atomic<bool> cancel{false};
    for (const bool background : {false, true}) {
        app::Engine engine(app::EngineMode::Offline);
        REQUIRE(engine.loadProject(held).has_value());
        REQUIRE(engine.saveProject(held).has_value()); // what it writes down about the first must not outlive it
        CHECK_FALSE(engine.hasAudio());
        CHECK(fence::refused(p.out / "song.wav"));
        if (background) {
            engine.adoptPrepared(app::prepareProject(mine, cancel, {})); // read while the first is still open
        }
        REQUIRE(engine.loadProject(mine).has_value());
        CHECK_FALSE(engine.arrivedFromElsewhere());
        CHECK(engine.hasAudio());
        CHECK(engine.unresolvedReferences().empty());
        CHECK_FALSE(fence::any());
    }
}

TEST_CASE("A project from elsewhere names no folder to read from or write to outside", "[integration][project][adr3500]") {
    const Places p("folders");
    json doc = elsewhere({{"assets", {{"scene", {{"kind", "composition"}, {"inline", {{"nodes", json::array()}}}, {"base", p.out.string()}}}}},
                          {"render", {{"path", (p.out / "frames").string()}}},
                          {"pathtrace", {{"path", "renders/a.png"}}}});
    const auto arrival = app::arrival::of(write(p.in / "p.json", doc), doc);
    REQUIRE(arrival != nullptr);
    static_cast<void>(app::arrival::hold(doc, *arrival));
    CHECK_FALSE(doc["assets"]["scene"].contains("base"));
    CHECK(doc["render"]["path"] == "");
    CHECK(doc["pathtrace"]["path"] == "renders/a.png");
}

TEST_CASE("A shader that came with a project is not drawn until its short run found nothing", "[integration][project][adr3500]") {
    const Places p("trial");
    const Record record(p);
    std::ofstream(p.in / "quick.wgsl") << kPlain;
    std::ofstream(p.in / "slow.wgsl") << kPlain << "// slow\n";
    const json shaders = json::array({{{"path", "quick.wgsl"}, {"stage", "background"}}, {{"path", "slow.wgsl"}, {"stage", "post"}}});
    const fs::path project = write(p.in / "p.json", elsewhere({{"shaders", shaders}}));
    int runs = 0;
    const auto trial = [&](const shaders::ShaderLayer& layer) { // says it, and runs nothing
        ++runs;
        return layer.path.filename() == "slow.wgsl" ? std::string("it takes too long") : std::string();
    };
    {
        app::Engine engine(app::EngineMode::Offline);
        REQUIRE(engine.loadProject(project).has_value());
        const auto& layers = engine.shaderLayers().layers();
        REQUIRE(layers.size() == 2);
        CHECK(engine.untriedShaders() == 2);
        CHECK_FALSE(layers[0]->shown());
        engine.tryShaders(trial, 1); // a window's frame: one, and the first is drawn before the next is tried
        CHECK(runs == 1);
        CHECK(engine.untriedShaders() == 1);
        CHECK(layers[0]->shown());
        CHECK_FALSE(layers[1]->shown());
        CHECK(engine.leftOut().empty());
        engine.tryShaders(trial, 1);
        CHECK(engine.untriedShaders() == 0);
        engine.tryShaders(trial);
        CHECK(runs == 2); // once each
        CHECK(layers[0]->shown());
        CHECK_FALSE(layers[1]->shown());
        REQUIRE(engine.leftOut().size() == 1);
        CHECK(engine.leftOut()[0].name == "slow.wgsl");
        CHECK(engine.leftOut()[0].detail == "it takes too long");
        REQUIRE(engine.saveProject(project).has_value());
    }
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadProject(project).has_value());
    const auto& layers = engine.shaderLayers().layers();
    REQUIRE(layers.size() == 2); // both are in the saved project
    CHECK(layers[0]->shown());
    CHECK_FALSE(layers[1]->shown()); // saving is not allowing
    REQUIRE(engine.loadProject(write(p.in / "mine.json", own({{"shaders", shaders}}))).has_value());
    CHECK(engine.untriedShaders() == 0);
    CHECK(engine.shaderLayers().layers()[1]->shown());
}
