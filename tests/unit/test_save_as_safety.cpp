// ADR-3278: a Save As that is refused has done nothing. The folder it was pointed at and the open session are exactly as
// they were; files it would have replaced are kept until the new project is known to open; and a link that leads
// nowhere is never written over. An ordinary Save does not point a project at a scene that is not there.
//
// Everything runs through a real `api::Session` over a real `app::Engine`, on small files made here.

#include "ai/tool_api.hpp"
#include "api/session.hpp"
#include "app/edit_capture.hpp"
#include "app/engine.hpp"
#include "assets/image.hpp"
#include "audio/audio_file.hpp"
#include "graph/graph.hpp"
#include "scene/composition.hpp"
#include "support/gltf_fixture.hpp"
#include "support/height_png.hpp"
#include "ui/edit_history.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <stdexcept>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("avgen_saveas_" + name + "_" + std::to_string(getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    return fs::weakly_canonical(dir);
}

void put(const fs::path& file, const std::string& text) {
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << text;
}

std::string readText(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

// Every entry under `dir`, hidden ones included: a file's bytes, a link's target, "/" for a folder.
std::map<std::string, std::string> tree(const fs::path& dir) {
    std::map<std::string, std::string> out;
    std::error_code ec;
    for (const auto& e : fs::recursive_directory_iterator(dir, ec)) {
        const std::string rel = e.path().lexically_relative(dir).generic_string();
        const auto status = e.symlink_status();
        out[rel] = fs::is_symlink(status)     ? "-> " + fs::read_symlink(e.path()).string()
                   : fs::is_directory(status) ? std::string("/")
                                              : readText(e.path());
    }
    return out;
}

// A project whose scene is not beside it and names a profile by a path of its own: <root>/work/tide/tide.json, its scene
// in tide/scenes/, the profile in tide/entities/, the song in tide/audio/.
struct Rig {
    fs::path root;
    fs::path work;
    fs::path project;
    fs::path scene;
    fs::path profile;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;

    explicit Rig(const std::string& name) : root(freshDir(name)), work(root / "work") {
        project = work / "tide" / "tide.json";
        scene = work / "tide" / "scenes" / "tide.scene.json";
        profile = work / "tide" / "entities" / "craft.profile.json";
        put(profile, R"({"format": "avgen-entity-profile", "seed": 7})");
        put(work / "tide" / "assets" / "notes.txt", "the project's own notes");
        put(scene, json{{"format", "avgen-scene"},
                        {"version", 1},
                        {"nodes", json::array({json{{"name", "craft"}, {"kind", "group"}}})},
                        {"entities", json::array({json{{"name", "craft"},
                                                       {"node", "craft"},
                                                       {"profile", "../entities/craft.profile.json"}}})}}
                       .dump(2));
        fs::create_directories(work / "tide" / "audio");
        REQUIRE(audio::AudioFile::fromInterleaved(std::vector<float>(8000, 0.1f), 1, 16000)
                    .writeWav(work / "tide" / "audio" / "song.wav")
                    .has_value());
        put(project, json{{"format", "avgen-project"},
                          {"version", 1},
                          {"assets", {{"audio", "audio/song.wav"},
                                      {"scene", {{"kind", "composition"}, {"path", "scenes/tide.scene.json"}}}}}}
                         .dump(2));
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        o.permissions.readRoots = {root};
        o.permissions.writeRoots = {work};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
        ok("project.open", json{{"path", project.string()}});
        REQUIRE(engine.composition() != nullptr);
        REQUIRE(engine.composition()->toJson().at("entities").size() == 1);
    }
    ~Rig() {
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    api::CallResult call(const std::string& tool, const json& args) { return s->call(tool, args); }
    api::CallResult ok(const std::string& tool, const json& args) {
        auto r = s->call(tool, args);
        INFO(tool << ": " << r.toWire().dump());
        REQUIRE(r.success);
        return r;
    }
    // What the session is, as far as a save or the title bar can see.
    json session() {
        const auto rev = engine.revisions();
        json stems = json::array();
        for (const auto& stem : engine.stems()) stems.push_back(stem.source.file.string());
        return json{{"project", engine.projectPath().string()},
                    {"scene", engine.compositionPath().string()},
                    {"audio", engine.audioPath().string()},
                    {"stems", stems},
                    {"base", engine.assets().resolve(".").string()},
                    {"graphs", graph::sourceDirectory().string()},
                    {"dirty", rev.dirty()},
                    {"revision", rev.project},
                    {"savedAt", rev.savedAt},
                    {"sceneEdited", engine.sceneDocumentEdited()},
                    {"document", engine.projectDocument(engine.projectPath())},
                    {"composition", engine.composition()->toJson()}};
    }
    // The original still saves and opens whole.
    void originalStillWorks() {
        ok("project.save", json::object());
        const json saved = json::parse(readText(project));
        const json& ref = saved.at("assets").at("scene").at("path");
        CHECK((ref.is_object() ? ref.at("path") : ref) == "scenes/tide.scene.json");
        const auto opened = ok("project.open", json{{"path", project.string()}, {"ifDirty", "discard"}});
        REQUIRE_FALSE(opened.result.contains("unresolved"));
        REQUIRE(engine.composition() != nullptr);
        CHECK(engine.composition()->toJson().at("entities").size() == 1);
    }
};

std::string messageOf(const api::CallResult& r) { return r.error ? r.error->message : std::string{}; }

} // namespace

TEST_CASE("A refused Save As changes neither the folder nor the session", "[saveas][api][adr3278]") {
    Rig rig("refused");
    const std::string bytes = readText(rig.profile);
    const fs::path to = rig.work / "moved";
    bool existing = false;
    SECTION("the folder is new") {}
    SECTION("the folder has other files in it") {
        put(to / "keep.txt", "mine");
        put(to / "assets" / "notes.txt", "the project's own notes"); // the same bytes: a file it would reuse
        existing = true;
    }
    // An edit that is not saved, and an undo that can take it back.
    ui::EditHistory history;
    app::EditCapture capture;
    capture.begin(rig.engine);
    rig.ok("parameter.set", json{{"path", "camera/exposure/compensation"}, {"value", 1.5}});
    history.push(capture.finish(rig.engine, "Exposure"));
    REQUIRE(history.undoSize() == 1);

    fs::remove(rig.profile); // the file the new scene cannot do without
    const auto folder = tree(rig.work);
    const json before = rig.session();
    REQUIRE(before.at("dirty") == true);

    const auto r = rig.call("project.save_as", json{{"path", (to / "copy.json").string()}});
    INFO(messageOf(r));
    CHECK_FALSE(r.success);
    CHECK(tree(rig.work) == folder);
    CHECK(fs::exists(to) == existing);
    CHECK(rig.session() == before);
    // Plain words, and the file that is missing.
    CHECK(messageOf(r).find("craft.profile.json") != std::string::npos);
    CHECK(messageOf(r).find("missing") != std::string::npos);
    CHECK(messageOf(r).find(".saving-") == std::string::npos);

    CHECK(history.undoSize() == 1);
    CHECK(history.undo(rig.engine).ok());
    put(rig.profile, bytes);
    rig.originalStillWorks();
}

TEST_CASE("A refused Save As over an existing project keeps every file of it", "[saveas][api][adr3278]") {
    Rig rig("overwrite");
    const fs::path to = rig.work / "older";
    put(to / "older.json", "the older project");
    put(to / "older.scene.json", "the older scene");
    put(to / "assets" / "notes.txt", "the older notes");
    fs::remove(rig.profile);
    const auto folder = tree(rig.work);
    const json before = rig.session();
    const auto r =
        rig.call("project.save_as", json{{"path", (to / "older.json").string()}, {"ifExists", "overwrite"}});
    INFO(messageOf(r));
    CHECK_FALSE(r.success);
    CHECK(tree(rig.work) == folder);
    CHECK(rig.session() == before);
}

TEST_CASE("Save As leaves a link that leads nowhere alone", "[saveas][api][adr3278]") {
    Rig rig("broken_link");
    const fs::path to = rig.work / "linked";
    fs::create_directories(to / "assets");
    fs::path link;
    SECTION("at the project file") { link = to / "linked.json"; }
    SECTION("at the scene file") { link = to / "linked.scene.json"; }
    SECTION("at a file it would copy") { link = to / "assets" / "notes.txt"; }
    fs::create_symlink(rig.root / "gone" / "file", link);
    const auto folder = tree(rig.work);
    const json before = rig.session();
    for (const char* mode : {"refuse", "overwrite"}) {
        INFO(mode);
        const auto r = rig.call("project.save_as", json{{"path", (to / "linked.json").string()}, {"ifExists", mode}});
        CHECK_FALSE(r.success);
        CHECK(tree(rig.work) == folder);
        CHECK_FALSE(fs::exists(rig.root / "gone"));
        CHECK(rig.session() == before);
    }
}

TEST_CASE("Save As never writes through a folder that is a link out of the project's place", "[saveas][api][adr3278]") {
    Rig rig("linked_folder");
    const fs::path to = rig.work / "fork";
    fs::create_directories(to);
    fs::create_directories(rig.root / "elsewhere");
    fs::create_directory_symlink(rig.root / "elsewhere", to / "assets");
    const auto folder = tree(rig.root);
    const auto r = rig.call("project.save_as", json{{"path", (to / "fork.json").string()}});
    INFO(messageOf(r));
    CHECK_FALSE(r.success);
    CHECK(tree(rig.root) == folder);
}

TEST_CASE("Save does not write a project whose scene file is gone or is not a scene", "[saveas][api][adr3278]") {
    Rig rig("gone_scene");
    rig.ok("parameter.set", json{{"path", "camera/exposure/compensation"}, {"value", 1.5}});
    const std::string scene = readText(rig.scene);
    SECTION("gone") { fs::remove(rig.scene); }
    SECTION("cut short") { put(rig.scene, scene.substr(0, scene.size() / 2)); }
    const auto folder = tree(rig.work);
    const auto r = rig.call("project.save", json::object());
    INFO(messageOf(r));
    CHECK_FALSE(r.success);
    CHECK(tree(rig.work) == folder);
    CHECK(rig.engine.revisions().dirty());
    CHECK(messageOf(r).find("tide.scene.json") != std::string::npos);

    // The work is not stuck: Save As writes the scene that is open.
    rig.ok("project.save_as", json{{"path", (rig.work / "tide" / "again.json").string()}});
    const auto opened = rig.ok("project.open", json{{"path", (rig.work / "tide" / "again.json").string()}});
    REQUIRE_FALSE(opened.result.contains("unresolved"));
    CHECK(rig.engine.composition()->toJson().at("entities").size() == 1);
}

TEST_CASE("A Save As that fails after the files are in place puts the files and the session back", "[saveas][adr3278]") {
    Rig rig("late");
    const fs::path to = rig.work / "older";
    put(to / "older.json", "the older project");
    put(to / "older.scene.json", "the older scene");
    put(to / "assets" / "notes.txt", "the older notes");
    rig.ok("parameter.set", json{{"path", "camera/exposure/compensation"}, {"value", 1.5}});
    const auto folder = tree(rig.work);
    const json before = rig.session();
    for (const std::string stop : {"files", "session", "project"}) {
        INFO(stop);
        app::Engine::SaveAsOptions options;
        options.overwrite = true;
        options.copies = {{rig.work / "tide" / "assets" / "notes.txt", "assets/notes.txt"}};
        options.checkpoint = [&](const char* step) -> Result<void> {
            if (step != stop) return {};
            CHECK(readText(to / "older.scene.json") != "the older scene"); // it is late: the new files are there
            return fail("stopped here");
        };
        const auto r = rig.engine.saveProjectAs(to / "older.json", options);
        REQUIRE_FALSE(r.has_value());
        CHECK(tree(rig.work) == folder);
        CHECK(rig.session() == before);
    }
    rig.originalStillWorks();
}

TEST_CASE("While Save As replaces files, the old ones are still on the disk", "[saveas][adr3278]") {
    Rig rig("crash");
    const fs::path to = rig.work / "older";
    put(to / "older.json", "the older project");
    put(to / "older.scene.json", "the older scene");
    app::Engine::SaveAsOptions options;
    options.overwrite = true;
    bool looked = false;
    options.checkpoint = [&](const char* step) -> Result<void> {
        if (std::string(step) != "project") return {};
        // What a power cut at this moment, the worst one, would leave.
        std::vector<std::string> kept;
        for (const auto& [name, bytes] : tree(to)) {
            if (bytes == "the older project" || bytes == "the older scene") kept.push_back(name);
        }
        CHECK(kept.size() == 2);
        looked = true;
        return {};
    };
    REQUIRE(rig.engine.saveProjectAs(to / "older.json", options).has_value());
    CHECK(looked);
    // Finished: the new project, and nothing hidden left beside it.
    for (const auto& [name, bytes] : tree(to)) {
        INFO(name);
        CHECK(name.find(".saving-") == std::string::npos);
        CHECK(bytes.find("the older") == std::string::npos);
    }
}

TEST_CASE("Save As refuses when the new scene would open without one of its nodes", "[saveas][api][adr3278]") {
    Rig rig("lost_node");
    const fs::path image = rig.work / "tide" / "hills.png";
    testsupport::writeHeightPng16(image, 9, 9, [](auto, auto) { return 0.5; });
    json scene = json::parse(readText(rig.scene));
    scene["nodes"].push_back(json{{"name", "land"}, {"kind", "terrain"}, {"world", {{"heightImage", "../hills.png"}}}});
    put(rig.scene, scene.dump());
    rig.ok("project.open", json{{"path", rig.project.string()}});
    REQUIRE(rig.engine.composition()->findNode("land") != nullptr);
    fs::remove(image);
    const auto folder = tree(rig.work);
    const auto r = rig.call("project.save_as", json{{"path", (rig.work / "moved" / "copy.json").string()}});
    INFO(messageOf(r));
    CHECK_FALSE(r.success);
    CHECK(messageOf(r).find("hills.png") != std::string::npos);
    CHECK(messageOf(r).find("Save still works") != std::string::npos);
    CHECK(tree(rig.work) == folder);
}

// The scene file is in another folder than the project here, so an edit the project cannot hold makes the save write a new
// one; without such an edit only the project is written.
TEST_CASE("Save keeps the work while a file the scene needs is missing", "[saveas][api][adr3278]") {
    for (const bool sceneEdited : {false, true}) {
        for (const bool profile : {false, true}) {
            DYNAMIC_SECTION((profile ? "a profile" : "a height image") << (sceneEdited ? ", with the scene to write" : ", project only")) {
                Rig rig("keeps_work");
                const fs::path image = rig.work / "tide" / "hills.png";
                testsupport::writeHeightPng16(image, 9, 9, [](auto, auto) { return 0.5; });
                json scene = json::parse(readText(rig.scene));
                scene["nodes"].push_back(json{{"name", "land"},
                                              {"kind", "terrain"},
                                              {"position", {1.0, 2.0, 3.0}},
                                              {"world", {{"heightImage", "../hills.png"}, {"size", {64.0, 64.0}}}}});
                put(rig.scene, scene.dump());
                rig.ok("project.open", json{{"path", rig.project.string()}});
                const json land = rig.engine.composition()->toJson().at("nodes").at(1);
                const fs::path file = profile ? rig.profile : image;
                const fs::path away = rig.root / "away";
                if (sceneEdited) {
                    rig.ok("document.patch", json{{"document", "scene"},
                                                  {"patch", json::array({json{{"op", "add"}, {"path", "/environment/background"}, {"value", {0.125, 0.0, 0.0}}}})}});
                }
                fs::rename(file, away);
                rig.ok("parameter.set", json{{"path", "camera/exposure/compensation"}, {"value", 1.5}});
                rig.ok("project.save", json::object());
                rig.ok("project.save", json::object()); // twice, in the session that still holds what is missing
                if (sceneEdited) {                      // and it writes the names the new scene file has
                    CHECK(rig.engine.composition()->toJson() == json::parse(readText(rig.work / "tide" / "tide.scene.json")));
                }

                // Opened, edited and saved while it is missing.
                rig.ok("project.open", json{{"path", rig.project.string()}});
                rig.ok("parameter.set", json{{"path", "camera/exposure/compensation"}, {"value", 1.25}});
                rig.ok("project.save", json::object());

                fs::rename(away, file);
                const auto opened = rig.ok("project.open", json{{"path", rig.project.string()}, {"ifDirty", "discard"}});
                CHECK_FALSE(opened.result.contains("unresolved"));
                REQUIRE(rig.engine.composition() != nullptr);
                CHECK(rig.engine.composition()->findNode("land") != nullptr);
                json now = rig.engine.composition()->toJson();
                CHECK(now.at("entities").size() == 1);
                json back = now.at("nodes").at(1);
                back["world"]["heightImage"] = land.at("world").at("heightImage"); // the same file, named from the scene's folder
                CHECK(back == land);
                if (sceneEdited) {
                    CHECK(now.at("environment").at("background").at(0) == 0.125);
                }
                CHECK(rig.engine.params().find("camera/exposure/compensation")->baseComponent(0) == 1.25f);
            }
        }
    }
}

// The reader keeps a node whose model is missing as it was written, with a key this build does not know: that stands in for a
// kind of file reference nobody has listed yet.
TEST_CASE("Save As refuses to lose a file named by something it does not know", "[saveas][api][adr3278]") {
    Rig rig("unknown_kind");
    put(rig.work / "tide" / "reels" / "sea.film", "a film");
    json scene = json::parse(readText(rig.scene));
    scene["nodes"].push_back(json{{"name", "screen"}, {"kind", "gltf"}, {"asset", "../gone.glb"}, {"film", "../reels/sea.film"}});
    put(rig.scene, scene.dump());
    rig.ok("project.open", json{{"path", rig.project.string()}});
    const auto folder = tree(rig.work);
    const json before = rig.session();
    const json to{{"path", (rig.work / "moved" / "copy.json").string()}};
    const auto r = rig.call("project.save_as", to);
    INFO(messageOf(r));
    CHECK_FALSE(r.success);
    CHECK(messageOf(r).find("../reels/sea.film") != std::string::npos);
    CHECK(tree(rig.work) == folder);
    CHECK(rig.session() == before);

    // Missing before the save, it does not stop one.
    fs::remove(rig.work / "tide" / "reels" / "sea.film");
    rig.ok("project.save_as", to);
}

TEST_CASE("Save As goes ahead when a file was missing already, and names it", "[saveas][api][adr3278]") {
    Rig rig("missing_already");
    const fs::path image = rig.work / "tide" / "grain.png";
    json scene = json::parse(readText(rig.scene));
    scene["materialPrograms"] = json::array(
        {json{{"name", "stone"},
              {"ops", json::array({json{{"kind", "constant"}, {"dst", 0}, {"constant", {0.5, 0.5, 0.5, 1.0}}}})},
              {"baseColor", 0},
              {"textures", json::array({json{{"name", "grain"}, {"path", "../grain.png"}, {"colorSpace", "srgb"}}})}}});
    // A node left out when the scene was opened is not a reason either.
    scene["nodes"].push_back(json{{"name", "stone"}, {"kind", "gltf"}, {"asset", "../gone.glb"}});
    put(rig.scene, scene.dump());
    fs::remove(rig.work / "tide" / "audio" / "song.wav");
    rig.ok("project.open", json{{"path", rig.project.string()}});
    REQUIRE(rig.engine.composition() != nullptr);
    const auto r = rig.ok("project.save_as", json{{"path", (rig.work / "moved" / "copy.json").string()}});
    const std::string missing = r.result.at("missing").dump();
    INFO(missing);
    CHECK(r.result.at("missing").size() == 3);
    CHECK(missing.find("song.wav") != std::string::npos);
    CHECK(missing.find("grain.png") != std::string::npos);
    CHECK(missing.find("gone.glb") != std::string::npos);
}

TEST_CASE("A project whose pictures an older Save As put in assets/textures opens and saves", "[saveas][api][adr3278]") {
    Rig rig("older_layout");
    const std::vector<std::uint8_t> px(4 * 4 * 4, 200);
    for (const char* at : {"assets/textures", "art/materials"}) { // the older one kept both
        fs::create_directories(rig.work / "tide" / at);
        REQUIRE(assets::writePng(rig.work / "tide" / at / "grain.png", 4, 4, px).has_value());
    }
    fs::copy_file(testsupport::writeTriangleGlb("older_" + std::to_string(getpid())), rig.work / "tide" / "assets" / "tri.glb");
    json scene = json::parse(readText(rig.scene));
    scene["nodes"].push_back(json{{"name", "tri"},
                                  {"kind", "gltf"},
                                  {"asset", "assets/tri.glb"},
                                  {"materialTextures", {{"material0", {{"baseColor", {{"asset", "assets/textures/grain.png"}}}}}}}});
    scene["entities"][0]["profile"] = "entities/craft.profile.json";
    put(rig.work / "tide" / "tide.scene.json", scene.dump());
    json project = json::parse(readText(rig.project));
    project["assets"]["scene"]["path"] = "tide.scene.json";
    put(rig.project, project.dump());
    const auto whole = [&](const fs::path& folder, const std::string& name) {
        const auto opened = rig.ok("project.open", json{{"path", (folder / (name + ".json")).string()}, {"ifDirty", "discard"}});
        CHECK_FALSE(opened.result.contains("unresolved"));
        rig.ok("project.save", json::object());
        const json saved = json::parse(readText(folder / (name + ".scene.json")));
        CHECK(saved.at("nodes").at(1).at("materialTextures").at("material0").at("baseColor").at("asset") == "assets/textures/grain.png");
        CHECK(fs::is_regular_file(folder / "assets/textures/grain.png"));
    };
    whole(rig.work / "tide", "tide");
    const auto forked = rig.ok("project.save_as", json{{"path", (rig.work / "moved" / "moved.json").string()}});
    CHECK(forked.result.at("missing").empty());
    whole(rig.work / "moved", "moved");
}

TEST_CASE("Save As does not write through a link inside its folder", "[saveas][api][adr3278]") {
    Rig rig("links_in");
    fs::create_directories(rig.root / "elsewhere");
    put(rig.root / "elsewhere" / "file", "somebody else's");
    fs::path to = rig.work / "fork";
    SECTION("the assets folder") {
        fs::create_directories(to);
        fs::create_directory_symlink(rig.root / "elsewhere", to / "assets");
    }
    SECTION("the folder above the project") {
        fs::create_directory_symlink(rig.root / "elsewhere", rig.work / "via");
        to = rig.work / "via" / "fork";
    }
    SECTION("one file it would copy") {
        fs::create_directories(to / "assets");
        fs::create_symlink(rig.root / "elsewhere" / "file", to / "assets" / "notes.txt");
    }
    SECTION("the scene file") {
        fs::create_directories(to);
        fs::create_symlink(rig.root / "elsewhere" / "file", to / "fork.scene.json");
    }
    const auto folder = tree(rig.root);
    const json before = rig.session();
    for (const char* mode : {"refuse", "overwrite"}) {
        const auto r = rig.call("project.save_as", json{{"path", (to / "fork.json").string()}, {"ifExists", mode}});
        INFO(mode << ": " << messageOf(r));
        CHECK_FALSE(r.success);
        CHECK(messageOf(r).find("is a link to '" + (rig.root / "elsewhere").string()) != std::string::npos);
        CHECK(messageOf(r).find("nothing was ") != std::string::npos);
        CHECK(tree(rig.root) == folder);
        CHECK(rig.session() == before);
    }
}

TEST_CASE("Save As works where the person's projects folder is itself a link", "[saveas][api][adr3278]") {
    Rig rig("links_above");
    fs::create_directory_symlink(rig.work, rig.root / "Projects");
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
    o.permissions.readRoots = {rig.root / "Projects"};
    o.permissions.writeRoots = {rig.root / "Projects"};
    rig.s.reset();
    auto made = api::Session::create(std::move(o), rig.host);
    REQUIRE(made.has_value());
    rig.s = std::move(*made);
    rig.s->pump();
    rig.ok("project.open", json{{"path", (rig.root / "Projects" / "tide" / "tide.json").string()}});
    const fs::path fork = rig.root / "Projects" / "fork";
    rig.ok("project.save_as", json{{"path", (fork / "fork.json").string()}});
    // The session is in the folder the person named, not in the one the link leads to.
    CHECK(rig.engine.projectPath() == fork / "fork.json");
    CHECK(rig.engine.compositionPath() == fork / "fork.scene.json");
    CHECK_FALSE(rig.engine.revisions().dirty());
    rig.ok("project.save", json::object());
    CHECK(fs::is_regular_file(rig.work / "fork" / "entities" / "craft.profile.json"));
    const auto opened = rig.ok("project.open", json{{"path", (rig.root / "Projects" / "fork" / "fork.json").string()}});
    CHECK_FALSE(opened.result.contains("unresolved"));
}

TEST_CASE("Save that writes the scene into the project's folder names its files from there", "[saveas][api][adr3278]") {
    Rig rig("scene_moves");
    const std::string original = readText(rig.scene);
    const auto redden = [&](double r) {
        rig.ok("document.patch", json{{"document", "scene"},
                                      {"patch", json::array({json{{"op", "add"}, {"path", "/environment/background"},
                                                                  {"value", {r, 0.0, 0.0}}}})}});
    };
    ui::EditHistory history;
    app::EditCapture capture;
    capture.begin(rig.engine);
    redden(1.0);
    history.push(capture.finish(rig.engine, "Background"));
    REQUIRE(history.undoSize() == 1);
    const auto names = tree(rig.work);
    rig.ok("project.save", json::object());
    CHECK(readText(rig.scene) == original);
    // One new file, nothing copied, nothing hidden left.
    auto expected = names;
    expected["tide/tide.scene.json"];
    auto now = tree(rig.work);
    REQUIRE(now.size() == expected.size());
    for (const auto& [name, bytes] : now) CHECK(expected.contains(name));

    redden(0.5);
    rig.ok("project.save", json::object()); // twice in a row
    CHECK(tree(rig.work).size() == expected.size());
    rig.ok("project.open", json{{"path", rig.project.string()}});
    REQUIRE(rig.engine.composition() != nullptr);
    CHECK(rig.engine.composition()->toJson().at("entities").at(0).at("profile") == "entities/craft.profile.json");
    CHECK(rig.engine.composition()->toJson().at("environment").at("background").at(0) == 0.5);
}

TEST_CASE("Undo and redo still work after a save has moved the scene", "[saveas][api][adr3278]") {
    Rig rig("undo_after");
    ui::EditHistory history;
    const auto edit = [&](double red) {
        app::EditCapture capture;
        capture.begin(rig.engine);
        rig.ok("document.patch",
               json{{"document", "scene"},
                    {"patch", json::array({json{{"op", "add"}, {"path", "/environment/background"}, {"value", {red, 0.0, 0.0}}}})}});
        history.push(capture.finish(rig.engine, "Edit"));
    };
    const auto red = [&] {
        REQUIRE(rig.engine.composition() != nullptr);
        const json doc = rig.engine.composition()->toJson();
        REQUIRE(doc.at("entities").size() == 1);
        return doc.at("environment").at("background").at(0).get<double>();
    };
    const double original = red();
    edit(0.25); // before the save
    SECTION("an ordinary save") { rig.ok("project.save", json::object()); }
    SECTION("a Save As") { rig.ok("project.save_as", json{{"path", (rig.work / "moved" / "copy.json").string()}}); }
    edit(0.75); // and after it
    REQUIRE(history.undoSize() == 2);

    // Each step, and that what it leaves can be saved and opened.
    const auto step = [&](const ui::EditApply& outcome, double expected) {
        INFO("to " << expected << ": " << (outcome.problems.empty() ? std::string() : outcome.problems.front()));
        CHECK(outcome.ok());
        CHECK(red() == expected);
        CHECK(rig.engine.composition()->toJson().at("entities").at(0).at("profile") == "entities/craft.profile.json");
    };
    step(history.undo(rig.engine), 0.25);
    step(history.undo(rig.engine), original);
    step(history.redo(rig.engine), 0.25);
    step(history.redo(rig.engine), 0.75);
    step(history.undo(rig.engine), 0.25);
    step(history.undo(rig.engine), original);
    rig.ok("project.save", json::object());
    const auto opened = rig.ok("project.open", json{{"path", rig.engine.projectPath().string()}});
    REQUIRE_FALSE(opened.result.contains("unresolved"));
    CHECK(red() == original);
}

TEST_CASE("The routes still drive their parameters after a save has read the scene again", "[saveas][api][adr3278]") {
    Rig rig("routes_after");
    params::ModRoute route;
    route.source = "audio.rms";
    route.target = "camera/exposure/compensation";
    rig.engine.modulator().addRoute(route);
    rig.engine.rebind();
    const auto bound = [&] {
        REQUIRE(rig.engine.modulator().routes().size() == 1);
        const params::IParameter* parameter = rig.engine.params().find("camera/exposure/compensation");
        REQUIRE(parameter != nullptr);
        return rig.engine.modulator().routes().front().targetParam == parameter;
    };
    REQUIRE(bound());
    rig.ok("project.save_as", json{{"path", (rig.work / "moved" / "copy.json").string()}});
    CHECK(bound());
    app::Engine::SaveAsOptions late; // and after one that failed once the scene had been read again
    late.checkpoint = [](std::string_view step) { return step == "session" ? fail("stopped here") : Result<void>{}; };
    REQUIRE_FALSE(rig.engine.saveProjectAs(rig.work / "third" / "third.json", late).has_value());
    CHECK(bound());
}

TEST_CASE("Save leaves a scene in another folder alone when the project can hold the edit", "[saveas][api][adr3278]") {
    Rig rig("no_scene_write");
    const auto before = tree(rig.work);
    rig.ok("parameter.set", json{{"path", "camera/exposure/compensation"}, {"value", 1.5}});
    rig.ok("project.save", json::object());
    auto after = tree(rig.work);
    CHECK(after.at("tide/tide.json") != before.at("tide/tide.json"));
    after["tide/tide.json"] = before.at("tide/tide.json");
    CHECK(after == before);
    rig.originalStillWorks();
}

TEST_CASE("Save As of a project renamed while it was open brings every file along", "[saveas][api][moved][adr3414]") {
    for (const char* renamed : {"renamed", "deeper/renamed.avgen"}) {
        INFO(renamed);
        Rig rig("moved");
        const fs::path now = rig.work / renamed;
        fs::create_directories(now.parent_path());
        fs::rename(rig.project.parent_path(), now);
        put(rig.work / "taken" / "taken.json", "{}");
        const json before = rig.session();

        CHECK_FALSE(rig.call("project.save_as", json{{"path", (rig.work / "taken" / "taken.json").string()}}).success);
        CHECK(rig.session() == before);
        CHECK_FALSE(fs::exists(rig.project.parent_path()));

        rig.ok("project.save_as", json{{"path", (rig.work / "next" / "next.json").string()}});
        CHECK_FALSE(fs::exists(rig.project.parent_path()));
        CHECK(readText(now / "assets" / "notes.txt") == "the project's own notes"); // the original is left as it is
        CHECK(readText(rig.work / "next" / "assets" / "notes.txt") == "the project's own notes");
        CHECK(fs::exists(rig.work / "next" / "audio" / "song.wav"));
        const auto opened = rig.ok("project.open", json{{"path", (rig.work / "next" / "next.json").string()}, {"ifDirty", "discard"}});
        CHECK_FALSE(opened.result.contains("unresolved"));
        REQUIRE(rig.engine.composition() != nullptr);
        CHECK(rig.engine.composition()->toJson().at("entities").size() == 1);
    }
}
