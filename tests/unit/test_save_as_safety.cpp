// ADR-3278: a Save As that is refused has done nothing. The folder it was pointed at and the open session are exactly as
// they were; files it would have replaced are kept until the new project is known to open; and a link that leads
// nowhere is never written over. An ordinary Save does not point a project at a scene that is not there.
//
// Everything runs through a real `api::Session` over a real `app::Engine`, on small files made here.

#include "ai/tool_api.hpp"
#include "api/session.hpp"
#include "app/edit_capture.hpp"
#include "app/engine.hpp"
#include "audio/audio_file.hpp"
#include "graph/graph.hpp"
#include "scene/composition.hpp"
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
    CHECK(tree(rig.work) == folder);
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
    rig.ok("project.save_as", json{{"path", (rig.root / "Projects" / "fork" / "fork.json").string()}});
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
