// ADR-2790..2793: a project is self-contained. Files it names from outside its folder are COPIED in by
// project.localize_assets (one undoable edit, the original left where it is), the repairs AV Gen can make are offered by
// project.list_fixes and made by project.apply_fix, and nothing new can name a file outside the project.
//
// Fixtures are tiny generated WAV files; nothing here reads a real or third-party asset.

#include "ai/tool_api.hpp"
#include "api/asset_root.hpp"
#include "api/session.hpp"
#include "app/edit_capture.hpp"
#include "app/engine.hpp"
#include "audio/audio_file.hpp"
#include "ui/edit_history.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <numbers>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kRate = 16000;

fs::path freshDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("avgen_selfc_" + name + "_" + std::to_string(getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    return fs::weakly_canonical(dir);
}

// Deterministic noise with a slow envelope, so two seeds are two "songs" and a shifted copy is the same song later.
std::vector<float> noise(double seconds, std::uint32_t seed, double shiftSeconds = 0.0) {
    const auto frames = static_cast<std::size_t>(seconds * kRate);
    const auto shift = static_cast<std::size_t>(shiftSeconds * kRate);
    std::vector<float> all(frames + shift, 0.0f);
    std::uint32_t state = seed;
    for (std::size_t i = 0; i < frames; ++i) {
        state = state * 1664525u + 1013904223u;
        const double t = static_cast<double>(i) / kRate;
        const double env = 0.35 + 0.65 * std::abs(std::sin(std::numbers::pi * t * 1.7));
        all[i + shift] = static_cast<float>(env * (static_cast<double>(state >> 8) / 8388608.0 - 1.0) * 0.6);
    }
    all.resize(frames);
    return all;
}

void writeWav(const fs::path& file, std::vector<float> samples) {
    fs::create_directories(file.parent_path());
    REQUIRE(audio::AudioFile::fromInterleaved(std::move(samples), 1, kRate).writeWav(file).has_value());
}

std::string code(const api::CallResult& r) {
    if (r.error) {
        UNSCOPED_INFO(r.error->message << " / " << r.error->recovery);
    }
    return r.error ? ai::toolErrorCodeName(r.error->code) : "none";
}

struct Rig {
    fs::path root;
    fs::path outside; // a read root, outside the project: where the songs are kept
    fs::path work;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;
    fs::path folder;
    fs::path project;
    explicit Rig(const std::string& name) : root(freshDir(name)), outside(root / "songs"), work(root / "work") {
        fs::create_directories(outside);
        fs::create_directories(work);
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        o.permissions.readRoots = {outside};
        o.permissions.writeRoots = {work};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
        const auto r = s->call("project.create", json{{"path", "tide/"}, {"scene", "empty"}});
        INFO(code(r));
        REQUIRE(r.success);
        folder = fs::path(r.result.at("folder").get<std::string>());
        project = fs::path(r.result.at("file").get<std::string>());
    }
    ~Rig() {
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    // The music and a stem, both kept outside the project, the way an example's or a desktop file is.
    void useOutsideFiles() {
        writeWav(outside / "Song.wav", noise(3.0, 7));
        writeWav(outside / "Kick.wav", noise(3.0, 11));
        REQUIRE(engine.loadAudio(outside / "Song.wav").has_value());
        audio::StemSource stem;
        stem.key = "kick";
        stem.label = "Kick";
        stem.file = outside / "Kick.wav";
        engine.setStems({stem});
        engine.bumpProjectRevision();
    }
    json report() {
        const auto r = s->call("project.refresh_assets", json::object());
        REQUIRE(r.success);
        return r.result;
    }
    api::CallResult localize(json args = json::object()) { return s->call("project.localize_assets", std::move(args)); }
};

} // namespace

TEST_CASE("Import copies the outside files into the project and points every reference at the copies",
          "[self-contained][api]") {
    Rig rig("copy");
    rig.useOutsideFiles();
    // One row per file: the music is the track and its clip, and was listed twice.
    const json before = rig.report();
    CHECK(before.at("externalCount").get<int>() == 2);
    CHECK(before.at("external").size() == 2);

    const auto r = rig.localize();
    INFO(code(r));
    REQUIRE(r.success);
    CHECK(r.result.at("files").size() == 2);
    CHECK(fs::exists(rig.folder / "audio" / "Song.wav"));
    CHECK(fs::exists(rig.folder / "audio" / "Kick.wav"));
    // Copied, not moved: the originals stay.
    CHECK(fs::exists(rig.outside / "Song.wav"));
    CHECK(fs::exists(rig.outside / "Kick.wav"));
    CHECK(fs::weakly_canonical(rig.engine.audioPath()) == fs::weakly_canonical(rig.folder / "audio" / "Song.wav"));
    REQUIRE(rig.engine.stems().size() == 1);
    CHECK(fs::weakly_canonical(rig.engine.stems()[0].source.file) ==
          fs::weakly_canonical(rig.folder / "audio" / "Kick.wav"));
    CHECK(rig.report().at("externalCount").get<int>() == 0);
    CHECK(rig.engine.revisions().dirty()); // an edit like any other: not saved for the person
}

TEST_CASE("Import can take one file, and a second Import finds nothing to do", "[self-contained][api]") {
    Rig rig("one");
    rig.useOutsideFiles();
    const auto r = rig.localize(json{{"files", json::array({(rig.outside / "Kick.wav").string()})}});
    REQUIRE(r.success);
    CHECK(r.result.at("files").size() == 1);
    CHECK(fs::exists(rig.folder / "audio" / "Kick.wav"));
    CHECK_FALSE(fs::exists(rig.folder / "audio" / "Song.wav"));
    CHECK(rig.report().at("externalCount").get<int>() == 1);
    REQUIRE(rig.localize().success);
    const auto again = rig.localize();
    REQUIRE(again.success);
    CHECK(again.result.at("files").empty());
}

TEST_CASE("Import's name collisions: the same bytes are reused, other bytes get a suffix", "[self-contained][api]") {
    Rig rig("collide");
    rig.useOutsideFiles();
    // A different "Kick.wav" is already in the project's audio folder; the music's twin has the same bytes.
    writeWav(rig.folder / "audio" / "Kick.wav", noise(3.0, 99));
    fs::copy_file(rig.outside / "Song.wav", rig.folder / "audio" / "Song.wav");
    const auto r = rig.localize();
    REQUIRE(r.success);
    CHECK(fs::exists(rig.folder / "audio" / "Kick-2.wav"));
    CHECK_FALSE(fs::exists(rig.folder / "audio" / "Song-2.wav"));
    for (const json& f : r.result.at("files")) {
        CHECK(f.at("copied").get<bool>() == (f.at("to").get<std::string>().find("Kick-2") != std::string::npos));
    }
    CHECK(fs::weakly_canonical(rig.engine.stems()[0].source.file) ==
          fs::weakly_canonical(rig.folder / "audio" / "Kick-2.wav"));
}

TEST_CASE("One undo puts the old references back", "[self-contained][api]") {
    Rig rig("undo");
    rig.useOutsideFiles();
    ui::EditHistory history;
    app::EditCapture capture;
    capture.begin(rig.engine);
    REQUIRE(rig.localize().success);
    history.push(capture.finish(rig.engine, "Import into the project"));
    REQUIRE(history.undoSize() == 1);
    CHECK(fs::weakly_canonical(rig.engine.stems()[0].source.file) ==
          fs::weakly_canonical(rig.folder / "audio" / "Kick.wav"));
    const ui::EditApply undone = history.undo(rig.engine);
    INFO((undone.problems.empty() ? std::string() : undone.problems.front()));
    CHECK(undone.ok());
    CHECK(fs::weakly_canonical(rig.engine.stems()[0].source.file) == fs::weakly_canonical(rig.outside / "Kick.wav"));
    CHECK(fs::weakly_canonical(rig.engine.audioPath()) == fs::weakly_canonical(rig.outside / "Song.wav"));
    CHECK(rig.report().at("externalCount").get<int>() == 2);
}

TEST_CASE("After an import the saved project loads with no outside references", "[self-contained][api]") {
    Rig rig("reload");
    rig.useOutsideFiles();
    REQUIRE(rig.localize().success);
    REQUIRE(rig.s->call("project.save", json::object()).success);
    const auto reopened = rig.s->call("project.open", json{{"path", rig.project.string()}, {"ifDirty", "discard"}});
    INFO(code(reopened));
    REQUIRE(reopened.success);
    const json report = rig.report();
    CHECK(report.at("externalCount").get<int>() == 0);
    CHECK(report.at("unresolvedCount").get<int>() == 0);
    REQUIRE(rig.engine.stems().size() == 1);
    CHECK(api::classifyReference(rig.folder, rig.engine.stems()[0].source.file).scope != api::ReferenceScope::External);
    CHECK(api::classifyReference(rig.folder, rig.engine.audioPath()).scope != api::ReferenceScope::External);
}

TEST_CASE("Files under the project folder are inside the project, wherever they sit in it", "[self-contained][api]") {
    Rig rig("inside");
    writeWav(rig.folder / "audio" / "Kick.wav", noise(2.0, 5));
    audio::StemSource stem;
    stem.key = "kick";
    stem.label = "Kick";
    stem.file = rig.folder / "audio" / "Kick.wav";
    rig.engine.setStems({stem});
    const json report = rig.report();
    CHECK(report.at("externalCount").get<int>() == 0);
    const auto r = rig.localize();
    REQUIRE(r.success);
    CHECK(r.result.at("files").empty()); // not listed, not imported, not moved
    CHECK(fs::exists(rig.folder / "audio" / "Kick.wav"));
}

TEST_CASE("A patch cannot name a new file from outside the project", "[self-contained][api]") {
    Rig rig("patch");
    writeWav(rig.outside / "Kick.wav", noise(2.0, 5));
    const auto r = rig.s->call(
        "document.patch",
        json{{"document", "project"},
             {"patch", json::array({json{{"op", "add"},
                                         {"path", "/assets/stems"},
                                         {"value", json::array({json{{"key", "kick"},
                                                                    {"file", (rig.outside / "Kick.wav").string()}}})}}})}});
    CHECK_FALSE(r.success);
    CHECK(rig.engine.stems().empty());
}

TEST_CASE("The assets folder, missing, is a repair offered once and made once", "[self-contained][fix]") {
    Rig rig("folder");
    std::error_code ec;
    fs::remove_all(rig.folder / "assets", ec);
    // Nothing in the project needs one: nothing to repair.
    const auto none = rig.s->call("project.list_fixes", json::object());
    REQUIRE(none.success);
    CHECK(none.result.at("fixes").empty());
    // A file that should be in it does.
    REQUIRE(rig.engine.saveProject(rig.project).has_value());
    json doc = json::parse(std::ifstream(rig.project));
    doc["assets"]["environment"] = "assets/skies/dusk.hdr";
    std::ofstream(rig.project) << doc.dump();
    REQUIRE(rig.engine.loadProject(rig.project).has_value());
    const auto listed = rig.s->call("project.list_fixes", json::object());
    REQUIRE(listed.success);
    REQUIRE(listed.result.at("fixes").size() == 1);
    CHECK(listed.result.at("fixes")[0].at("kind") == "assets_folder");
    const auto made = rig.s->call("project.apply_fix", json{{"ids", json::array({"assets_folder"})}});
    REQUIRE(made.success);
    CHECK(fs::is_directory(rig.folder / "assets"));
    CHECK(rig.s->call("project.list_fixes", json::object()).result.at("fixes").empty());
}

TEST_CASE("A stem whose file turned up in the project is relinked", "[self-contained][fix]") {
    Rig rig("relink");
    writeWav(rig.folder / "audio" / "Kick.wav", noise(2.0, 5));
    // The project names the stem where it is not: the file is not there, but one of that name is in the project.
    audio::StemSource stem;
    stem.key = "kick";
    stem.label = "Kick";
    stem.file = rig.folder / "old-place" / "Kick.wav";
    rig.engine.setStems({stem});
    REQUIRE(rig.s->call("project.save", json::object()).success);
    const auto reopened = rig.s->call("project.open", json{{"path", rig.project.string()}, {"ifDirty", "discard"}});
    REQUIRE(reopened.success);
    // The load relinks by name where it can; move the file out of reach so it did not, then bring it back.
    const auto listed = rig.s->call("project.list_fixes", json::object());
    REQUIRE(listed.success);
    for (const json& f : listed.result.at("fixes")) {
        if (f.at("kind") == "relink") {
            const auto made = rig.s->call("project.apply_fix", json{{"ids", json::array({f.at("id")})}});
            REQUIRE(made.success);
        }
    }
    REQUIRE(rig.engine.stems().size() == 1);
    CHECK(fs::exists(rig.engine.stems()[0].source.file));
    CHECK(rig.report().at("unresolvedCount").get<int>() == 0);
}

TEST_CASE("A stem that lines up with the mix at another offset gets a repair; one that matches nothing gets none",
          "[self-contained][fix]") {
    Rig rig("offset");
    writeWav(rig.outside / "Mix.wav", noise(12.0, 3));
    writeWav(rig.outside / "Late.wav", noise(12.0, 3, 0.1));     // the same song, 100 ms late
    writeWav(rig.outside / "Other.wav", noise(12.0, 4242));      // another song's stem
    REQUIRE(rig.engine.loadAudio(rig.outside / "Mix.wav").has_value());

    SECTION("a clear lag is offered, and applying it aligns the stem") {
        audio::StemSource stem;
        stem.key = "late";
        stem.label = "Late";
        stem.file = rig.outside / "Late.wav";
        rig.engine.setStems({stem});
        const auto listed = rig.s->call("project.list_fixes", json::object());
        REQUIRE(listed.success);
        const json* offer = nullptr;
        for (const json& f : listed.result.at("fixes")) {
            if (f.at("kind") == "stem_offset") offer = &f;
        }
        REQUIRE(offer != nullptr);
        const auto made = rig.s->call("project.apply_fix", json{{"ids", json::array({offer->at("id")})}});
        REQUIRE(made.success);
        CHECK(std::abs(std::abs(rig.engine.stems()[0].source.offsetSeconds) - 0.1) < 0.005);
        for (const json& f : rig.s->call("project.list_fixes", json::object()).result.at("fixes")) {
            CHECK(f.at("kind") != "stem_offset");
        }
    }
    SECTION("stems that start together seconds before the mix get one repair that moves them all") {
        std::vector<audio::StemSource> stems;
        std::vector<float> mix;
        for (const std::uint32_t seed : {21u, 22u, 23u}) {
            const std::vector<float> part = noise(20.0, seed);
            mix.resize(part.size(), 0.0f);
            for (std::size_t k = 0; k < part.size(); ++k) mix[k] += 0.3f * part[k];
            audio::StemSource stem;
            stem.key = stem.label = "part" + std::to_string(seed);
            stem.file = rig.outside / (stem.key + ".wav");
            writeWav(stem.file, noise(20.0, seed, 1.89));
            stems.push_back(stem);
        }
        writeWav(rig.outside / "Whole.wav", mix);
        REQUIRE(rig.engine.loadAudio(rig.outside / "Whole.wav").has_value());
        rig.engine.setStems(stems);
        std::vector<json> offers;
        for (const json& f : rig.s->call("project.list_fixes", json::object()).result.at("fixes")) {
            if (f.at("kind") == "stem_offset") offers.push_back(f);
        }
        REQUIRE(offers.size() == 1);
        CHECK(offers[0].at("target") == "*");
        REQUIRE(rig.s->call("project.apply_fix", json{{"ids", json::array({offers[0].at("id")})}}).success);
        for (const auto& s : rig.engine.stems()) {
            CHECK(std::abs(s.source.offsetSeconds + 1.89) < 0.001);
        }
        for (const json& f : rig.s->call("project.list_fixes", json::object()).result.at("fixes")) {
            CHECK(f.at("kind") != "stem_offset");
        }
    }
    SECTION("no clear match, no repair") {
        audio::StemSource stem;
        stem.key = "other";
        stem.label = "Other";
        stem.file = rig.outside / "Other.wav";
        rig.engine.setStems({stem});
        for (const json& f : rig.s->call("project.list_fixes", json::object()).result.at("fixes")) {
            CHECK(f.at("kind") != "stem_offset");
        }
    }
}

// A scene names meshes in more places than a node's own `asset` (a procedural source, a scatter layer). Save As copies
// every one into the new project and writes the project-relative path, and a .gltf keeps its textures/ sub-folder.
TEST_CASE("Save As copies a procedural source's mesh into the project and writes its project-relative path",
          "[self-contained][api]") {
    Rig rig("procmesh");
    const fs::path meshDir = rig.outside / "meshes";
    fs::create_directories(meshDir / "data");
    {
        std::ofstream bin(meshDir / "data" / "tri.bin", std::ios::binary);
        const float v[9] = {0, 0, 0, 1, 0, 0, 0, 1, 0};
        bin.write(reinterpret_cast<const char*>(v), sizeof v);
    }
    json gltf = {{"asset", {{"version", "2.0"}}},
                 {"buffers", json::array({{{"uri", "data/tri.bin"}, {"byteLength", 36}}})},
                 {"bufferViews", json::array({{{"buffer", 0}, {"byteOffset", 0}, {"byteLength", 36}}})},
                 {"accessors", json::array({{{"bufferView", 0}, {"componentType", 5126}, {"count", 3}, {"type", "VEC3"},
                                              {"min", {0, 0, 0}}, {"max", {1, 1, 0}}}})},
                 {"meshes", json::array({{{"primitives", json::array({{{"attributes", {{"POSITION", 0}}}}})}}})},
                 {"nodes", json::array({{{"mesh", 0}}})},
                 {"scenes", json::array({{{"nodes", {0}}}})},
                 {"scene", 0}};
    {
        std::ofstream out(meshDir / "tri.gltf");
        out << gltf.dump();
    }
    json doc = rig.engine.composition()->toJson();
    doc["nodes"] = json::array(
        {{{"name", "rock"},
          {"kind", "procedural"},
          {"procedural", {{"source", {{"kind", "mesh"}, {"asset", (meshDir / "tri.gltf").string()}}},
                          {"distribution", {{"kind", "single"}}}}}}});
    REQUIRE(rig.engine.setCompositionJson(doc).has_value());

    const fs::path fork = rig.work / "Fork";
    const auto r = rig.s->call("project.save_as", json{{"path", fork.string() + "/"}});
    INFO(code(r));
    REQUIRE(r.success);
    CHECK(fs::exists(fork / "assets" / "models" / "tri" / "tri.gltf"));
    CHECK(fs::exists(fork / "assets" / "models" / "tri" / "data" / "tri.bin"));
    std::ifstream in(fork / "Fork.scene.json");
    const json scene = json::parse(in);
    CHECK(scene.at("nodes").at(0).at("procedural").at("source").at("asset") == "assets/models/tri/tri.gltf");
    CHECK(fs::exists(meshDir / "tri.gltf")); // copied, not moved
}

// ADR-3091 (amended): the art applications' sources (art/src/<app>/), their hand-offs and engine-ready output (art/), and
// the person's attachments (references/) are the project's too, so Save As into another folder carries all of them,
// copied byte for byte. A link inside them is never followed out of the project.
TEST_CASE("Save As into another folder carries the whole art/ folder and references/, as copies",
          "[self-contained][api][adr3091]") {
    Rig rig("artcopy");
    const auto saved = rig.s->call("project.save", json::object());
    INFO(code(saved));
    REQUIRE(saved.success);
    const auto put = [](const fs::path& p, const std::string& text) {
        fs::create_directories(p.parent_path());
        std::ofstream(p, std::ios::binary) << text;
    };
    put(rig.folder / "art" / "src" / "blender" / "rocks.blend", "BLENDER-v405 source");
    put(rig.folder / "art" / "src" / "houdini" / "rocks.py", "geo = hou.node('/obj')");
    put(rig.folder / "art" / "src" / "houdini" / "rocks.hipnc", "HIPNC");
    put(rig.folder / "art" / "work" / "rocks" / "rocks.obj", "o rocks");
    put(rig.folder / "art" / "out" / "rocks.glb", "glTF");
    put(rig.folder / "references" / "pack" / "brief.txt", "a brief");
    put(rig.outside / "secret.txt", "outside");
    fs::create_symlink(rig.outside / "secret.txt", rig.folder / "art" / "src" / "leak.txt");

    const auto r = rig.s->call("project.save_as", json{{"path", (rig.work / "fork" / "fork.json").string()}});
    INFO(code(r));
    REQUIRE(r.success);
    const fs::path to = rig.work / "fork";
    for (const char* rel : {"art/src/blender/rocks.blend", "art/src/houdini/rocks.py", "art/src/houdini/rocks.hipnc",
                            "art/work/rocks/rocks.obj", "art/out/rocks.glb", "references/pack/brief.txt"}) {
        INFO(rel);
        CHECK(fs::is_regular_file(fs::symlink_status(to / rel)));
    }
    std::ifstream blend(to / "art" / "src" / "blender" / "rocks.blend");
    std::string text;
    std::getline(blend, text);
    CHECK(text == "BLENDER-v405 source");
    // The link is not copied, and nothing outside the project came with it.
    CHECK_FALSE(fs::exists(fs::symlink_status(to / "art" / "src" / "leak.txt")));
    // The originals stay.
    CHECK(fs::exists(rig.folder / "art" / "src" / "blender" / "rocks.blend"));
}
