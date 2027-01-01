// ADR-3413: Export for Sharing. What goes into the copy, what never does, no path of this Mac in it, and that a copy that
// cannot be made leaves everything as it was.

#include "export_copy.hpp"

#include "api/session.hpp"
#include "app/engine.hpp"
#include "app/project_package.hpp"
#include "assets/image.hpp"
#include "core/hash.hpp"
#include "scene/composition.hpp"
#include "ui/studio/export_model.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <thread>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;
namespace exporting = app::exporting;

namespace {

void put(const fs::path& file, const std::string& bytes) {
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << bytes;
}

std::string text(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// A one-triangle model with its geometry in it and a picture beside it.
std::string model(const std::string& picture) {
    return json{{"asset", {{"version", "2.0"}}},
                {"scene", 0},
                {"scenes", json::array({json{{"nodes", {0}}}})},
                {"nodes", json::array({json{{"mesh", 0}}})},
                {"meshes", json::array({json{{"primitives", json::array({json{{"attributes", {{"POSITION", 0}}}, {"material", 0}}})}}})},
                {"materials", json::array({json{{"pbrMetallicRoughness", {{"baseColorTexture", {{"index", 0}}}}}}})},
                {"textures", json::array({json{{"source", 0}}})},
                {"images", json::array({json{{"uri", picture}}})},
                {"accessors", json::array({json{{"bufferView", 0}, {"componentType", 5126}, {"count", 3}, {"type", "VEC3"},
                                                {"min", {0, 0, 0}}, {"max", {0, 0, 0}}}})},
                {"bufferViews", json::array({json{{"buffer", 0}, {"byteOffset", 0}, {"byteLength", 36}}})},
                {"buffers", json::array({json{{"byteLength", 36},
                                              {"uri", "data:application/octet-stream;base64," + std::string(48, 'A')}}})}}
        .dump();
}

void picture(const fs::path& file) {
    const std::vector<std::uint8_t> rgba(2 * 2 * 4, 200);
    fs::create_directories(file.parent_path());
    REQUIRE(assets::writePng(file, 2, 2, rgba).has_value());
}

std::set<std::string> names(const fs::path& dir) {
    std::set<std::string> out;
    std::error_code ec;
    for (const auto& e : fs::recursive_directory_iterator(dir, ec)) {
        if (!e.is_directory()) {
            out.insert(e.path().lexically_relative(dir).generic_string());
        }
    }
    return out;
}

// Files whose text has `what` in it.
std::set<std::string> with(const fs::path& dir, const std::string& what) {
    std::set<std::string> out;
    for (const std::string& name : names(dir)) {
        if (text(dir / name).find(what) != std::string::npos) {
            out.insert(name);
        }
    }
    return out;
}

// A project "Tide" with everything a project gathers while it is worked on.
struct Rig {
    fs::path root;
    fs::path project; // <root>/work/Tide
    app::Engine engine{app::EngineMode::Offline};

    explicit Rig(const std::string& name) {
        root = fs::temp_directory_path() / ("avgen_export_" + name + "_" + std::to_string(::getpid()));
        fs::remove_all(root);
        project = root / "work" / "Tide";
        fs::create_directories(project);
        root = fs::weakly_canonical(root);
        project = root / "work" / "Tide";
        put(project / "assets" / "models" / "boat.gltf", model("skin.png"));
        picture(project / "assets" / "models" / "skin.png");
        put(project / "assets" / "models" / "LICENSE.txt", "Boat model by A. Maker, free to share.");
        put(project / "assets" / "models" / "unused.gltf", model("skin.png"));
        const auto entry = [&](const char* id, const char* path, json source) {
            return json{{"id", id}, {"path", path}, {"type", "models"}, {"size", fs::file_size(project / path)},
                        {"sha256", *sha256File(project / path)}, {"source", std::move(source)}};
        };
        put(project / "assets" / "manifest.json",
            json{{"format", "avgen-project-assets"}, {"version", 1},
                 {"assets", json::array({entry("asset://project/models/boat.gltf", "assets/models/boat.gltf",
                                               json{{"file", (project / "art" / "out" / "hull.gltf").string()},
                                                    {"author", "A. Maker"}, {"licence", "CC BY 4.0"}}),
                                         entry("asset://project/models/unused.gltf", "assets/models/unused.gltf", json{{"author", "Nobody Used"}})})}}
                .dump(2));
        // The work around it.
        put(project / "art" / "src" / "blender" / "hull.blend", "BLENDER hull");
        put(project / "art" / "src" / "blender" / "hull.blend1", "BLENDER older");
        put(project / "art" / "src" / "blender" / "other.blend", "BLENDER other");
        put(project / "art" / "out" / "hull.gltf", model("skin.png"));
        put(project / "art" / "tmp" / "work.txt", "work file");
        put(project / "renders" / "tide.mp4", "a finished video");
        put(project / "renders" / "iterations" / "try.mp4", "a try");
        put(project / "renders" / "still.png", "a picture on the way");
        put(project / "references" / "look.png", "a review picture");
        put(project / ".avgen" / "history" / "1.json", "{\"was\": 1}");
        put(project / ".avgen" / "chat.jsonl", "{\"said\": \"hello\"}");
        put(project / "reports" / "report.md", "a report");
        put(project / "takes" / "night" / "take.json", "{}");
        put(project / "Tide.scene.json",
            json{{"format", "avgen-scene"}, {"version", 1},
                 {"nodes", json::array({json{{"name", "boat"}, {"kind", "gltf"}, {"asset", "asset://project/models/boat.gltf"}}})}}
                .dump());
        put(project / "Tide.json",
            json{{"format", "avgen-project"}, {"version", 1},
                 {"assets", {{"scene", {{"kind", "composition"}, {"path", "Tide.scene.json"}}}}},
                 {"creativeDirection", {{"look", {{"text", "Like the film in " + (root / "work" / "refs" / "sea.mov").string() + ", but slower"}, {"status", "yours"}}}}}}
                .dump());
        const auto opened = engine.loadProject(project / "Tide.json");
        INFO((opened ? std::string() : opened.error().message));
        REQUIRE(opened.has_value());
        REQUIRE(engine.composition() != nullptr);
        REQUIRE(engine.composition()->nodes().size() == 1);
        engine.renderSettings().outputPath = root / "work" / "out" / "last.mp4";
    }
    ~Rig() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    [[nodiscard]] fs::path target(const std::string& name = "Tide for You") const { return root / "work" / (name + ".avgen"); }
    // What else is in the folder the copy goes to: no hidden folder may stay.
    [[nodiscard]] std::set<std::string> beside() const {
        std::set<std::string> out;
        for (const auto& e : fs::directory_iterator(root / "work")) {
            out.insert(e.path().filename().string());
        }
        return out;
    }
};

struct ShellProgram { // a program that speaks as `avgen --export-order` does
    fs::path file;
    ShellProgram(const fs::path& at, const std::string& body) : file(at) {
        put(file, "#!/bin/sh\n" + body);
        fs::permissions(file, fs::perms::owner_all);
    }
};

} // namespace

TEST_CASE("An export has the project and the files it uses, and nothing else", "[export]") {
    Rig rig("contents");
    const auto before = names(rig.project);
    const auto made = exportCopy(rig.engine, rig.target());
    INFO((made ? std::string() : made.error().message));
    REQUIRE(made.has_value());
    const fs::path copy = rig.target();
    CHECK(names(copy) == std::set<std::string>{".avgen/package.json", "Tide for You.json", "Tide for You.scene.json",
                                               "assets/manifest.json", "assets/models/boat.gltf", "assets/models/skin.png",
                                               "credits.txt", "licences/models LICENSE.txt"});
    CHECK(made->item == copy);
    CHECK(made->files == names(copy).size());
    CHECK(made->bytes > 0);
    CHECK(made->withoutSource.empty()); // the box is off: nothing was looked for
    // It is a project under its new name.
    const auto file = app::package::projectFileIn(copy);
    REQUIRE(file.has_value());
    CHECK(file->filename() == "Tide for You.json");
    // The direction text and the credits are there, the unused model's are not.
    CHECK_FALSE(with(copy, "but slower").empty());
    CHECK(text(copy / "credits.txt").find("A. Maker") != std::string::npos);
    CHECK(text(copy / "credits.txt").find("CC BY 4.0") != std::string::npos);
    CHECK(with(copy, "Nobody Used").empty());
    // The project itself is as it was.
    CHECK(names(rig.project) == before);
    CHECK(rig.engine.projectPath() == rig.project / "Tide.json");
    CHECK(rig.beside() == std::set<std::string>{"Tide", "Tide for You.avgen"});
}

TEST_CASE("A logo over the picture goes with an export, from the project and from elsewhere", "[export][picture]") {
    Rig rig("logo");
    picture(rig.project / "assets" / "textures" / "logo.png");
    picture(rig.root / "elsewhere" / "badge.png");
    REQUIRE(rig.engine.addPictureLayer(rig.project / "assets" / "textures" / "logo.png").has_value());
    REQUIRE(rig.engine.addPictureLayer(rig.root / "elsewhere" / "badge.png").has_value());
    const auto made = exportCopy(rig.engine, rig.target());
    INFO((made ? std::string() : made.error().message));
    REQUIRE(made.has_value());
    CHECK(names(rig.target()).count("assets/textures/logo.png") == 1);
    CHECK(names(rig.target()).count("assets/textures/badge.png") == 1);
    CHECK(with(rig.target(), rig.root.string()).empty());
    app::Engine opened(app::EngineMode::Offline);
    REQUIRE(opened.loadProject(rig.target() / "Tide for You.json").has_value());
    CHECK(opened.unresolvedReferences().empty());
    std::size_t inside = 0;
    for (const auto& file : opened.referencedFiles()) {
        inside += file.parent_path() == rig.target() / "assets" / "textures" ? 1 : 0;
    }
    CHECK(inside == 2);
}

TEST_CASE("An exported copy says it came from someone else, and nothing in it is left out", "[export][adr3500]") {
    Rig rig("arrived");
    REQUIRE(exportCopy(rig.engine, rig.target()).has_value());
    const fs::path file = rig.target() / "Tide for You.json";
    const auto doc = nlohmann::json::parse(text(file));
    REQUIRE(doc.contains("arrived"));
    CHECK(doc["arrived"].value("from", "") == "elsewhere");
    CHECK_FALSE(doc["arrived"].value("id", "").empty());
    CHECK_FALSE(nlohmann::json::parse(text(rig.project / "Tide.json")).contains("arrived"));
    CHECK_FALSE(rig.engine.arrivedFromElsewhere());
    app::Engine opened(app::EngineMode::Offline);
    REQUIRE(opened.loadProject(file).has_value());
    CHECK(opened.arrivedFromElsewhere());
    CHECK(opened.leftOut().empty());
    CHECK(opened.unresolvedReferences().empty());
}

TEST_CASE("Nothing in an exported copy names a folder of this Mac", "[export]") {
    Rig rig("paths");
    const bool everything = GENERATE(false, true);
    REQUIRE(exportCopy(rig.engine, rig.target(), {everything, everything, false}).has_value());
    const fs::path copy = rig.target();
    CHECK(with(copy, rig.root.string()).empty());
    CHECK(with(copy, rig.root.filename().string()).empty());
    if (const char* home = std::getenv("HOME"); home != nullptr && std::string(home).size() > 1) {
        CHECK(with(copy, home).empty());
    }
    CHECK(with(copy, "last.mp4").empty());             // where the last render went
    CHECK_FALSE(with(copy, "film in sea.mov").empty()); // a sentence keeps the file's name
}

TEST_CASE("A string loses the folders in it and keeps the rest", "[export]") {
    const fs::path own = "/Users/somebody/Projects/Tide";
    const auto cut = [&](const char* s) { return exporting::withoutFullPaths(s, own); };
    CHECK(cut("/Users/somebody/Projects/Tide/audio/song.wav") == "audio/song.wav");
    CHECK(cut("/Users/somebody/Music/My Song.wav") == "My Song.wav");
    CHECK(cut("/Volumes/Drive/a b/c.exr") == "c.exr");
    CHECK(cut("see /Users/somebody/Music/a.wav, then go on") == "see a.wav, then go on");
    CHECK(cut("file:///Users/somebody/Music/a.wav") == "a.wav");
    CHECK(cut("https://example.com/Users/a/b") == "https://example.com/Users/a/b");
    CHECK(cut("read https://example.com/home/page here") == "read https://example.com/home/page here");
    CHECK(cut("camera/fov") == "camera/fov");
    CHECK(cut("asset://project/models/boat.glb") == "asset://project/models/boat.glb");
    CHECK(cut("/entities/boat") == "/entities/boat");
    CHECK(cut("1/2 and 3/4") == "1/2 and 3/4");
}

TEST_CASE("Each box adds what it says and only that", "[export]") {
    Rig rig("boxes");
    const auto plain = [&] {
        REQUIRE(exportCopy(rig.engine, rig.target("plain")).has_value());
        std::set<std::string> out;
        for (std::string n : names(rig.target("plain"))) {
            out.insert(n.starts_with("plain") ? n.substr(5) : n);
        }
        return out;
    }();
    const auto added = [&](const exporting::Boxes& boxes) {
        const auto made = exportCopy(rig.engine, rig.target("more"), boxes);
        INFO((made ? std::string() : made.error().message));
        REQUIRE(made.has_value());
        std::set<std::string> out;
        for (std::string n : names(rig.target("more"))) {
            n = n.starts_with("more") ? n.substr(4) : n;
            if (!plain.contains(n)) {
                out.insert(n);
            }
        }
        return out;
    };
    SECTION("the source of a used model, found by the name it was exported under") {
        CHECK(added({.sources = true}) == std::set<std::string>{"art/src/blender/hull.blend"});
    }
    SECTION("the finished videos, not the tries") {
        CHECK(added({.videos = true}) == std::set<std::string>{"renders/tide.mp4"});
    }
}

TEST_CASE("A model's source is found by what is recorded, then by its bytes, then by its name", "[export]") {
    Rig rig("sources");
    const fs::path models = rig.project / "assets" / "models";
    const fs::path blender = rig.project / "art" / "src" / "blender";
    const auto found = [&](const fs::path& m) {
        std::set<std::string> out;
        for (const fs::path& f : exporting::findSources(rig.project, {m}).files) {
            out.insert(f.filename().string());
        }
        return out;
    };
    CHECK(found(models / "boat.gltf") == std::set<std::string>{"hull.blend"});
    put(models / "raft.glb", "the raft's bytes");
    CHECK(found(models / "raft.glb").empty());
    CHECK(exporting::findSources(rig.project, {models / "raft.glb"}).without == std::vector<std::string>{"raft"});
    put(rig.project / "art" / "out" / "other.glb", "the raft's bytes");
    CHECK(found(models / "raft.glb") == std::set<std::string>{"other.blend"});
    put(models / "crab-3.glb", "crab");
    put(blender / "crab.blend", "crab scene");
    put(blender / "crab.blend1", "crab scene, older");
    CHECK(found(models / "crab-3.glb") == std::set<std::string>{"crab.blend"});
    // A numbered one goes along only when it is newer.
    put(blender / "crab-2.blend", "crab scene, two");
    fs::last_write_time(blender / "crab-2.blend", fs::last_write_time(blender / "crab.blend") - std::chrono::hours(1));
    CHECK(found(models / "crab-3.glb") == std::set<std::string>{"crab.blend"});
    fs::last_write_time(blender / "crab-2.blend", fs::last_write_time(blender / "crab.blend") + std::chrono::hours(1));
    CHECK(found(models / "crab-3.glb") == std::set<std::string>{"crab.blend", "crab-2.blend"});
    put(models / "smoke.glb", "smoke");
    put(rig.project / "art" / "src" / "houdini" / "smoke.hipnc", "hip");
    put(rig.project / "art" / "src" / "houdini" / "smoke.py", "py");
    CHECK(found(models / "smoke.glb") == std::set<std::string>{"smoke.hipnc", "smoke.py"});
}

TEST_CASE("An export never takes the place of something unless it was told to, and gives it back when it fails", "[export]") {
    Rig rig("replace");
    const fs::path copy = rig.target();
    put(copy / "old.json", "what was there");
    CHECK_FALSE(exportCopy(rig.engine, copy).has_value());
    CHECK(names(copy) == std::set<std::string>{"old.json"});

    exporting::Hooks hooks;
    bool away = false;
    hooks.beforePlaceForTest = [&]() -> Result<void> {
        away = !fs::exists(copy);
        return fail("the disk said no");
    };
    const auto made = exportCopy(rig.engine, copy, {}, true, hooks);
    REQUIRE_FALSE(made.has_value());
    CHECK(away);
    CHECK(made.error().message.find("the disk said no") != std::string::npos);
    CHECK(text(copy / "old.json") == "what was there");
    CHECK(rig.beside() == std::set<std::string>{"Tide", "Tide for You.avgen"});

    REQUIRE(exportCopy(rig.engine, copy, {}, true).has_value());
    CHECK_FALSE(fs::exists(copy / "old.json"));
    CHECK(fs::exists(copy / "Tide for You.json"));
    CHECK(rig.beside() == std::set<std::string>{"Tide", "Tide for You.avgen"});
}

TEST_CASE("A stopped export leaves nothing", "[export]") {
    Rig rig("stop");
    std::atomic<bool> stop{false};
    exporting::Hooks hooks;
    hooks.stop = &stop;
    const double at = GENERATE(0.0, 0.2, 0.62, 0.8, 0.85);
    hooks.progress = [&](double p, const std::string&) { stop = stop || p >= at; };
    const auto made = exportCopy(rig.engine, rig.target(), {}, false, hooks);
    REQUIRE_FALSE(made.has_value());
    CHECK(made.error().message == exporting::kStopped);
    CHECK(rig.beside() == std::set<std::string>{"Tide"});
}

TEST_CASE("Only an export's own leftover is cleared, and only when its program is gone", "[export]") {
    Rig rig("leftovers");
    const fs::path work = rig.root / "work";
    const std::string prefix = exporting::kHiddenPrefix;
    json dead = exporting::markFor(::getpid());
    dead["started"] = "1.000001"; // the number was used again since
    put(work / (prefix + "dead") / exporting::kMarkFile, dead.dump());
    put(work / (prefix + "dead") / "half.json", "half");
    put(work / (prefix + "live") / exporting::kMarkFile, exporting::markFor(::getpid()).dump());
    put(work / (prefix + "unmarked") / "mine.txt", "a person's");
    put(work / (prefix + "strange") / exporting::kMarkFile, "not ours");
    put(work / "Other" / exporting::kMarkFile, dead.dump());
    // One that ended with the item it was replacing in its hands.
    put(work / (prefix + "held") / exporting::kMarkFile, dead.dump());
    put(work / (prefix + "held") / "replaced" / "Old.avgen" / "Old.json", "old");
    // One that ended after its copy was in place: the item it replaced is not put back.
    put(work / (prefix + "done") / exporting::kMarkFile, dead.dump());
    put(work / (prefix + "done") / "old" / "Gone.avgen" / "Gone.json", "gone");
    CHECK(exporting::clearLeftovers(work) == 3);
    CHECK(rig.beside() == std::set<std::string>{"Tide", prefix + "live", prefix + "unmarked", prefix + "strange", "Other", "Old.avgen"});
    CHECK(text(work / "Old.avgen" / "Old.json") == "old");
}

TEST_CASE("A leftover that will not go keeps its mark, and goes the next time", "[export]") {
    Rig rig("stubborn");
    const fs::path hidden = rig.root / "work" / (std::string(exporting::kHiddenPrefix) + "stuck");
    json dead = exporting::markFor(::getpid());
    dead["started"] = "1.000001";
    put(hidden / exporting::kMarkFile, dead.dump());
    put(hidden / "old" / "locked" / "a.json", "a");
    fs::permissions(hidden / "old" / "locked", fs::perms::owner_read | fs::perms::owner_exec);
    exporting::clearLeftovers(rig.root / "work");
    CHECK(fs::exists(hidden / exporting::kMarkFile));
    fs::permissions(hidden / "old" / "locked", fs::perms::owner_all);
    exporting::clearLeftovers(rig.root / "work");
    CHECK_FALSE(fs::exists(hidden));
}

TEST_CASE("Where a copy cannot go is said before anything is made", "[export]") {
    Rig rig("places");
    const fs::path file = rig.project / "Tide.json";
    CHECK(exporting::placeProblem(rig.target(), file).empty());
    CHECK_FALSE(exporting::placeProblem(rig.project / "Inside.avgen", file).empty());
    CHECK_FALSE(exporting::placeProblem(rig.root / "nowhere" / "A.avgen", file).empty());
    CHECK_FALSE(exporting::placeProblem(rig.root / "work" / "A", file).empty());
    CHECK(exporting::defaultPlace(file) == rig.root / "work" / "Tide (shared).avgen");
    CHECK(exporting::defaultPlace(rig.root / "work" / "Reef.avgen" / "Tide.json") == rig.root / "work" / "Reef (shared).avgen");
    put(exporting::defaultPlace(file) / "x", "x");
    CHECK(exporting::freePlace(exporting::defaultPlace(file)) == rig.root / "work" / "Tide (shared) 2.avgen");
}

TEST_CASE("The second process's words become progress and an answer, and it ends when it is told to", "[export]") {
    const fs::path dir = fs::temp_directory_path() / ("avgen_export_process_" + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir / "scratch");
    exporting::Order order;
    order.snapshot = dir / "scratch" / "a.json";
    order.target = dir / "A.avgen";
    std::vector<std::string> said;
    std::atomic<bool> stop{false};
    exporting::Hooks hooks;
    hooks.stop = &stop;
    hooks.progress = [&](double, const std::string& what) { said.push_back(what); };
    SECTION("done") {
        const ShellProgram p(dir / "p.sh", "[ \"$1\" = --export-order ] && [ -f \"$2\" ] || exit 9\n"
                                           "echo '{\"progress\": 0.5, \"phase\": \"Half\"}'\necho noise\n"
                                           "echo '{\"report\": {\"item\": \"/x/A.avgen\", \"bytes\": 7, \"files\": 2}}'\n");
        const auto made = exporting::inProcessOf(p.file)(order, hooks);
        REQUIRE(made.has_value());
        CHECK(made->bytes == 7);
        CHECK(said == std::vector<std::string>{"Half"});
    }
    SECTION("an error") {
        const ShellProgram p(dir / "p.sh", "echo '{\"error\": \"no room\"}'\nexit 3\n");
        const auto made = exporting::inProcessOf(p.file)(order, hooks);
        REQUIRE_FALSE(made.has_value());
        CHECK(made.error().message == "no room");
    }
    SECTION("it dies") {
        const ShellProgram p(dir / "p.sh", "exit 1\n");
        CHECK_FALSE(exporting::inProcessOf(p.file)(order, hooks).has_value());
    }
    SECTION("stopped: its input ends") {
        const ShellProgram p(dir / "p.sh", "echo '{\"progress\": 0.1, \"phase\": \"Going\"}'\ncat > /dev/null\necho ended > '" +
                                               (dir / "ended").string() + "'\n");
        hooks.progress = [&](double, const std::string&) { stop = true; };
        const auto made = exporting::inProcessOf(p.file)(order, hooks);
        REQUIRE_FALSE(made.has_value());
        CHECK(made.error().message == exporting::kStopped);
        CHECK(fs::exists(dir / "ended"));
    }
    fs::remove_all(dir);
}

TEST_CASE("The sheet starts with every box off, looks for sources only when asked, and asks before it replaces", "[export][studio]") {
    Rig rig("sheet");
    ui::studio::ExportModel sheet;
    const auto settled = [&] {
        for (int i = 0; i < 1000 && (!sheet.contents() || sheet.lookingForSources()); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        const auto c = sheet.contents();
        REQUIRE(c.has_value());
        return *c;
    };
    sheet.open(exporting::usedFiles(rig.engine), {});
    CHECK(sheet.boxes() == exporting::Boxes{});
    CHECK(std::string(sheet.name.data()) == "Tide (shared)");
    CHECK(sheet.target() == rig.root / "work" / "Tide (shared).avgen");
    auto c = settled();
    CHECK(c.sources.what.empty());
    CHECK(c.withoutSource.empty());
    CHECK(c.videos.what == "1 video");
    CHECK(c.recordings.what == "1 recording");
    const auto plain = c.total(sheet.boxes());
    sheet.setBoxes({.videos = true});
    CHECK(settled().total(sheet.boxes()) == plain + c.videos.bytes);
    sheet.setBoxes({.sources = true});
    CHECK(sheet.contents().has_value()); // what is known stays while they are looked for
    c = settled();
    CHECK(c.sources.what == "1 source file");
    CHECK(c.total(sheet.boxes()) == plain + c.sources.bytes);

    CHECK(sheet.problem().empty());
    CHECK_FALSE(sheet.asksToReplace());
    fs::create_directories(sheet.target());
    CHECK(sheet.asksToReplace());
    sheet.askToReplace();
    CHECK(sheet.replacing());
    CHECK_FALSE(sheet.asksToReplace());
    sheet.location = rig.root;
    CHECK_FALSE(sheet.replacing());
    // The next one starts afresh.
    sheet.open(exporting::usedFiles(rig.engine), {});
    CHECK(sheet.boxes() == exporting::Boxes{});
    CHECK(sheet.asksToReplace());
}

TEST_CASE("A project renamed while it is open: the sheet counts the files where they are now", "[export][studio][moved]") {
    Rig rig("sheet-moved");
    const auto before = exporting::usedFiles(rig.engine);
    const auto thereBefore = std::ranges::count_if(before.files, [](const fs::path& f) { return fs::exists(f); });
    const fs::path old = rig.engine.projectPath().parent_path();
    const fs::path now = old.parent_path() / "Low Tide.avgen";
    fs::rename(old, now);
    const auto after = exporting::usedFiles(rig.engine);
    CHECK(after.project.parent_path() == now);
    const auto there = [](const exporting::Used& used) { return std::ranges::count_if(used.files, [](const fs::path& f) { return fs::exists(f); }); };
    CHECK(there(after) == thereBefore);
    CHECK(thereBefore >= 2); // the scene and its model
    CHECK(rig.engine.projectPath().parent_path() == old);
}

// ---- project.export ---------------------------------------------------------------------------------------------------

namespace {

struct ToolRig : Rig {
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;
    explicit ToolRig(const std::string& name, bool studio = true) : Rig(name) {
        exporting::Exporter::shared().setRunner([](const exporting::Order& o, const exporting::Hooks& h) { return exporting::run(o, h); });
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::StudioAgent, "avgen-studio", "1"};
        o.permissions.openProjectFolder = studio; // Studio's assistant: the open project's folder and nothing else
        if (!studio) {
            o.permissions.writeRoots = {root / "work"};
        }
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
    }
    ~ToolRig() {
        s.reset();
        exporting::Exporter::shared().setRunner({});
    }
    json wait(const api::CallResult& started) {
        INFO(started.toWire().dump());
        REQUIRE(started.success);
        REQUIRE(started.job.has_value());
        const auto done = s->call("job.wait", json{{"id", *started.job}, {"timeoutMs", 60000}});
        INFO(done.toWire().dump());
        REQUIRE(done.success);
        return done.result;
    }
};

} // namespace

TEST_CASE("project.export makes the sheet's copy beside the project, with the extras off", "[export][tools]") {
    ToolRig rig("tool");
    const auto started = rig.s->call("project.export", json::object());
    const json done = rig.wait(started);
    CHECK(done.at("state") == "succeeded");
    const fs::path copy = rig.root / "work" / "Tide (shared).avgen";
    CHECK(started.result.at("path") == copy.string());
    CHECK(done.at("result").at("path") == copy.string());
    CHECK(done.at("result").at("bytes").get<std::uint64_t>() > 0);
    CHECK_FALSE(done.at("result").contains("withoutSource"));
    CHECK(done.at("result").at("leftOut").dump().find("live recordings") != std::string::npos);
    CHECK_FALSE(fs::exists(copy / "art"));
    CHECK_FALSE(fs::exists(copy / "renders"));
    CHECK_FALSE(fs::exists(copy / "takes"));
    CHECK(rig.engine.projectPath() == rig.project / "Tide.json");
    // A second one takes a free name of its own.
    const auto again = rig.s->call("project.export", json{{"includeVideos", true}});
    CHECK(rig.wait(again).at("result").at("path") == (rig.root / "work" / "Tide (shared) 2.avgen").string());
    CHECK(fs::exists(rig.root / "work" / "Tide (shared) 2.avgen" / "renders" / "tide.mp4"));
}

TEST_CASE("project.export writes only where the session may, and never over anything", "[export][tools]") {
    SECTION("Studio's assistant has no other place than the one beside the project") {
        ToolRig rig("tool_place");
        const auto r = rig.s->call("project.export", json{{"path", (rig.root / "work" / "Mine.avgen").string()}});
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code == ai::ToolErrorCode::PermissionDenied);
        CHECK(rig.beside() == std::set<std::string>{"Tide"});
    }
    SECTION("a session with a write root") {
        ToolRig rig("tool_root", false);
        const fs::path taken = rig.root / "work" / "Mine.avgen";
        put(taken / "old", "old");
        const auto r = rig.s->call("project.export", json{{"path", taken.string()}});
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code == ai::ToolErrorCode::Conflict);
        CHECK(r.error->details.at("free") == (rig.root / "work" / "Mine 2.avgen").string());
        CHECK(text(taken / "old") == "old");
        const auto outside = rig.s->call("project.export", json{{"path", (rig.root / "Out.avgen").string()}});
        REQUIRE_FALSE(outside.success);
        CHECK(outside.error->code == ai::ToolErrorCode::PermissionDenied);
        const auto good = rig.s->call("project.export", json{{"path", (rig.root / "work" / "Mine 2").string()}});
        CHECK(rig.wait(good).at("result").at("path") == (rig.root / "work" / "Mine 2.avgen").string());
    }
}

TEST_CASE("One export runs at a time, the sheet's or the assistant's, and job.cancel stops it", "[export][tools]") {
    ToolRig rig("tool_one");
    auto& exporter = exporting::Exporter::shared();
    std::atomic<bool> entered{false};
    std::atomic<bool> stopped{false};
    exporter.setRunner([&](const exporting::Order&, const exporting::Hooks& h) -> Result<exporting::Report> {
        entered = true;
        h.progress(0.4, "Copying");
        while (!h.stop->load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        stopped = true;
        return fail("{}", exporting::kStopped);
    });
    const auto started = rig.s->call("project.export", json::object());
    REQUIRE(started.success);
    CHECK(exporter.state().running);
    CHECK(exporter.state().who == "avgen-studio");
    CHECK_FALSE(ui::studio::exportStatus(exporter.state()).empty()); // the person sees it
    const auto second = rig.s->call("project.export", json::object());
    REQUIRE_FALSE(second.success);
    CHECK(second.error->code == ai::ToolErrorCode::Busy);
    CHECK_FALSE(exporter.start({}, nullptr).has_value()); // the sheet's
    // Cancel an export that is under way: a job cancelled before its thread has started never reaches the runner, and on a
    // busy machine that thread can be slow to start.
    for (const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
         !entered && std::chrono::steady_clock::now() < until;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    REQUIRE(entered);
    REQUIRE(rig.s->call("job.cancel", json{{"id", *started.job}}).success);
    CHECK(rig.wait(started).at("state") == "cancelled");
    CHECK(stopped);
    CHECK_FALSE(exporter.state().running);
    CHECK(ui::studio::exportEnd(exporter.state()).title.empty()); // the one who stopped it knows
    CHECK(rig.beside() == std::set<std::string>{"Tide"});
}
