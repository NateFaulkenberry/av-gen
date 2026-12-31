// ADR-3385: the clean-up's reading and removing halves, on made-up projects in temporary folders.
#include "app/project_cleaner.hpp"
#include "app/project_cleanup_run.hpp"
#include "app/project_cleanup_scan.hpp"
#include "app/project_users.hpp"

#include "assets/asset_catalog.hpp"
#include "assets/image.hpp"
#include "assets/small_copies.hpp"
#include "assets/studio_files.hpp"
#include "assets/video_writer.hpp"
#include "core/hash.hpp"
#include "core/project_use.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <thread>
#include <utility>

extern char** environ;

using namespace avgen;
using namespace avgen::app::cleanup;
namespace fs = std::filesystem;
using nlohmann::json;

namespace {

// Round 1 began on 1 Jan, round 2 on 2 Jan, round 3 on 3 Jan 2026. Files are dated on their round's day.
struct Project {
    fs::path base, dir;
    Project() {
        std::string name = (fs::temp_directory_path() / "avgen-cleanup-XXXXXX").string();
        base = fs::weakly_canonical(::mkdtemp(name.data()));
        dir = base / "cave";
        fs::create_directories(dir / ".avgen/studio");
        for (int n = 1; n <= 3; ++n) {
            journal({{"v", 1}, {"type", "iteration"}, {"id", "s/task-" + std::to_string(n)}, {"n", n}, {"request", "go"}, {"at", day(n)}});
        }
        write("cave.json", R"({"format":"avgen-project","scene":"cave.scene.json"})", 3);
        write("cave.scene.json", R"({"nodes":[]})", 3);
    }
    ~Project() {
        std::error_code ec;
        fs::remove_all(base, ec);
    }
    Project(const Project&) = delete;
    Project& operator=(const Project&) = delete;

    static std::string day(int n) { return "2026-01-0" + std::to_string(n) + "T08:00:00Z"; }
    void journal(const json& record) const { std::ofstream(dir / ".avgen/studio/journal.jsonl", std::ios::app) << record.dump() << "\n"; }
    void date(const fs::path& file, int round) const {
        const auto t = std::chrono::sys_days(std::chrono::year(2026) / 1 / round) + std::chrono::hours(9);
        fs::last_write_time(file, std::chrono::file_clock::from_sys(t));
    }
    void write(const std::string& path, const std::string& text, int round) const {
        fs::create_directories((dir / path).parent_path());
        std::ofstream(dir / path, std::ios::binary) << text;
        date(dir / path, round);
    }
    // A picture an agent rendered, with its record.
    void still(const std::string& path, int round) const {
        write(path, "picture " + path, round);
        record(path + ".avgen-render.json", "capture", {path}, round);
    }
    void record(const std::string& at, const std::string& kind, const std::vector<std::string>& files, int round, const std::string& role = "art") const {
        json outputs = json::array();
        for (const std::string& f : files) {
            const std::string text = read(f);
            outputs.push_back({{"path", fs::path(f).lexically_relative(fs::path(at).parent_path()).generic_string()}, {"bytes", text.size()}, {"sha256", sha256Hex(text)}});
        }
        write(at, json{{"format", "avgen-render"}, {"version", 1}, {"id", "s/job-" + at}, {"kind", kind}, {"outputs", outputs}, {"created", day(round)}, {"finished", day(round)},
                       {"request", {{"start", 0.0}, {"end", 2.0}}},
                       {"provenance", {{"actor", {{"role", role}}}, {"session", {{"client", {{"kind", role == "person" ? "studio" : "studio-agent"}}}}}}}}.dump(), round);
    }
    [[nodiscard]] std::string read(const std::string& path) const {
        std::ifstream in(dir / path, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), {}};
    }
    [[nodiscard]] bool has(const std::string& path) const { return fs::exists(fs::symlink_status(dir / path)); }
    [[nodiscard]] Plan plan(Level level = Level::Balanced) const {
        auto facts = scanProject(dir, {});
        REQUIRE(facts);
        LinkCache cache;
        auto p = planProject(dir, *facts, level, cache);
        REQUIRE(p);
        return *p;
    }
    [[nodiscard]] static RunHooks hooks() {
        RunHooks h;
        h.smallCopy = [](const fs::path&, const fs::path& to) -> Result<void> {
            std::ofstream(to) << "small";
            return {};
        };
        h.clipFrame = [](const fs::path&, double, const fs::path& to) -> Result<void> {
            std::ofstream(to) << "frame";
            return {};
        };
        return h;
    }
    RunReport run(const Plan& p, const RunHooks& h = hooks()) const {
        auto r = runCleanup(dir, p, h);
        REQUIRE(r);
        return *r;
    }
    // Everything in the folder with its content, for "nothing was touched".
    [[nodiscard]] std::map<std::string, std::string> contents() const {
        std::map<std::string, std::string> out;
        for (const auto& e : fs::recursive_directory_iterator(base)) {
            if (e.is_regular_file()) {
                std::ifstream in(e.path(), std::ios::binary);
                out[e.path().string()] = {std::istreambuf_iterator<char>(in), {}};
            }
        }
        return out;
    }
};

} // namespace

TEST_CASE("the clean-up empties a project of its old pictures and leaves the rest", "[cleanup]") {
    const Project p;
    for (int n = 1; n <= 3; ++n) {
        const std::string r = std::to_string(n);
        for (int i = 0; i < 7; ++i) {
            p.still("renders/checks/r" + r + "_" + std::to_string(i) + ".png", n);
        }
        std::vector<std::string> frames;
        for (int i = 0; i < 4; ++i) {
            frames.push_back("renders/checks/walk" + r + "/frame_00000" + std::to_string(i) + ".png");
            p.write(frames.back(), "frame " + frames.back(), n);
        }
        p.record("renders/checks/walk" + r + "/avgen-render.json", "sequence", frames, n);
    }
    p.write("renders/holiday.png", "mine", 1);
    p.write("audio/song.wav", "song", 1);
    p.write("renders/export.png", "person", 1);
    p.record("renders/export.png.avgen-render.json", "capture", {"renders/export.png"}, 1, "person");
    const RunReport r = p.run(p.plan());
    CHECK(r.skipped.empty());
    CHECK(p.has("renders/checks/r3_0.png"));
    CHECK(p.has("renders/checks/walk3/frame_000002.png"));
    CHECK_FALSE(p.has("renders/checks/walk1")); // the emptied folder too
    CHECK_FALSE(p.has("renders/checks/walk2"));
    CHECK_FALSE(p.has("renders/checks/r1_0.png"));
    CHECK_FALSE(p.has("renders/checks/r1_0.png.avgen-render.json"));
    CHECK(p.read("renders/holiday.png") == "mine");
    CHECK(p.read("renders/export.png") == "person");
    CHECK(p.read("audio/song.wav") == "song");
    CHECK(r.smallCopies == 8);
    CHECK(p.read(std::string(kSmallCopies) + "/" + smallCopyName("renders/checks/r2_6.png")) == "small");
    // A second time there is nothing left to do.
    const RunReport again = p.run(p.plan());
    CHECK(again.removed.empty());
    CHECK(again.skipped.empty());
}

TEST_CASE("the clean-up keeps a recording, its sound and every render of it", "[cleanup]") {
    const Project p;
    const std::string take = "takes/Take 2026-01-01 08.00.00/";
    p.write(take + "take.json", R"({"format":"avgen-take","audio":{"file":"audio.wav"}})", 1);
    p.write(take + "events.log", "events", 1);
    p.write(take + "audio.wav", "the performance", 1);
    p.write("assets/audio/performance.wav", "the performance", 1);
    p.write("assets/manifest.json", json{{"format", "avgen-project-assets"}, {"version", 2}, {"assets", {{{"id", "asset://project/audio/performance.wav"}, {"type", "audio"},
        {"path", "assets/audio/performance.wav"}, {"sha256", sha256Hex("the performance")}, {"importedBy", {{"role", "art"}}}}}}}.dump(), 1);
    p.write("art/work/performance.wav", "the performance", 1);
    p.record("art/work/performance.wav.avgen-render.json", "sequence", {"art/work/performance.wav"}, 1);
    // An agent rendered the take twice, as a film and as frames, and the same things of the project itself.
    const auto render = [&](const std::string& at, const std::vector<std::string>& files, const char* where) {
        for (const std::string& f : files) {
            p.write(f, "drawn " + f, 1);
        }
        p.record(at, "sequence", files, 1);
        if (where != nullptr) {
            json j = json::parse(p.read(at));
            j[where]["take"] = std::string_view(where) == "request" ? json("Take 2026-01-01 08.00.00") : json{{"name", "Take 2026-01-01 08.00.00"}};
            p.write(at, j.dump(), 1);
        }
    };
    const std::vector<std::string> kept{"renders/take.mp4", "renders/take/frame_000000.png", "renders/take/frame_000001.png"};
    render("renders/take.mp4.avgen-render.json", {kept[0]}, "provenance");
    render("renders/take/avgen-render.json", {kept[1], kept[2]}, "request");
    render("renders/check/avgen-render.json", {"renders/check/frame_000000.png"}, nullptr);
    const auto before = p.contents();
    for (const Level level : {Level::Least, Level::Balanced, Level::More}) {
        (void)p.run(p.plan(level));
    }
    CHECK_FALSE(p.has("renders/check/frame_000000.png")); // the clean-up did run
    const auto after = p.contents();
    for (const auto& [file, text] : before) {
        if (file.find("renders/check") == std::string::npos && file.find("/.avgen/") == std::string::npos) {
            INFO(file);
            CHECK(after.contains(file));
            CHECK((after.contains(file) && after.at(file) == text));
        }
    }
}

TEST_CASE("the clean-up never follows a link or touches what it leads to", "[cleanup]") {
    const Project p;
    fs::create_directories(p.base / "outside");
    std::ofstream(p.base / "outside/theirs.png") << "picture renders/checks/link.png";
    p.still("renders/checks/link.png", 1);
    fs::remove(p.dir / "renders/checks/link.png");
    fs::create_symlink(p.base / "outside/theirs.png", p.dir / "renders/checks/link.png");
    fs::create_directory_symlink(p.base / "outside", p.dir / "renders/checks/folder");
    fs::create_hard_link(p.base / "outside/theirs.png", p.dir / "renders/checks/second.png");
    const auto before = p.contents();
    const Plan plan = p.plan(Level::Least);
    CHECK(plan.find("renders/checks/link.png")->action == Action::Keep);
    CHECK(plan.find("renders/checks/folder/theirs.png") == nullptr); // never looked into
    CHECK(p.run(plan).removed.empty());
    CHECK(p.contents() == before);

    SECTION("nor when a plan says so") {
        Plan forged;
        const auto item = [&](const std::string& path) {
            Item i;
            i.path = path;
            i.action = Action::Go;
            const fs::path at = p.dir / path;
            i.bytes = fs::file_size(at);
            struct stat st {};
            REQUIRE(::stat(at.c_str(), &st) == 0);
            i.modified = st.st_mtimespec.tv_sec;
            i.sha256 = sha256Hex(p.read(path));
            forged.items.push_back(i);
        };
        for (const char* path : {"renders/checks/link.png", "renders/checks/folder/theirs.png", "renders/checks/second.png", "renders/../../outside/theirs.png",
                                 "../outside/theirs.png", "cave.json", ".avgen/studio/journal.jsonl"}) {
            item(path);
        }
        const RunReport r = p.run(forged);
        CHECK(r.removed.empty());
        CHECK(r.skipped.size() == forged.items.size());
        CHECK(p.contents() == before);
    }
    SECTION("nor when a folder becomes a link after the plan") {
        p.still("renders/checks/sub/a.png", 1);
        const Plan ahead = p.plan(Level::Least);
        fs::create_directories(p.base / "outside/sub");
        fs::rename(p.dir / "renders/checks/sub/a.png", p.base / "outside/sub/a.png");
        fs::remove_all(p.dir / "renders/checks/sub");
        fs::create_directory_symlink(p.base / "outside/sub", p.dir / "renders/checks/sub");
        CHECK(ahead.find("renders/checks/sub/a.png")->action != Action::Keep);
        CHECK(p.run(ahead).removed.empty());
        CHECK(fs::exists(p.base / "outside/sub/a.png"));
    }
}

TEST_CASE("a file that changed after the plan stays", "[cleanup]") {
    const Project p;
    for (int i = 0; i < 9; ++i) {
        p.still("renders/checks/a" + std::to_string(i) + ".png", 1);
    }
    const Plan plan = p.plan(Level::Least);
    REQUIRE(plan.find("renders/checks/a0.png")->action == Action::Go);
    p.write("renders/checks/a0.png", "Picture renders/checks/a0.png", 1); // the same size and time, other content
    p.write("renders/checks/a1.png", "longer than it was, by far, at the same time", 1);
    p.date(p.dir / "renders/checks/a2.png", 2);
    RunHooks h = Project::hooks();
    h.beforeRemoveForTest = [&](const std::string& path) { // replaced between the last look and the removal
        if (path == "renders/checks/a3.png") {
            fs::remove(p.dir / path);
            p.write(path, "picture " + path, 1);
        }
    };
    const RunReport r = p.run(plan, h);
    for (const char* f : {"a0.png", "a1.png", "a2.png", "a3.png"}) {
        CHECK(p.has(std::string("renders/checks/") + f));
        CHECK(p.has(std::string("renders/checks/") + f + ".avgen-render.json")); // still says who made it
    }
    CHECK_FALSE(p.has("renders/checks/a8.png"));
    CHECK(r.skipped.size() == 8);
}

TEST_CASE("a clean-up that is cut off halfway is finished by the next one", "[cleanup]") {
    const Project whole;
    const Project cut;
    for (const Project* p : {&whole, &cut}) {
        std::vector<std::string> frames;
        for (int i = 0; i < 9; ++i) {
            p->still("renders/checks/a" + std::to_string(i) + ".png", 1);
            frames.push_back("renders/checks/walk/frame_00000" + std::to_string(i) + ".png");
            p->write(frames.back(), "f" + std::to_string(i), 1);
        }
        p->record("renders/checks/walk/avgen-render.json", "sequence", frames, 1);
    }
    CHECK_FALSE(whole.run(whole.plan()).stopped);
    int rounds = 0;
    for (bool more = true; more && rounds < 100; ++rounds) { // stopped after every third file
        int left = 3;
        RunHooks h = Project::hooks();
        h.beforeRemoveForTest = [&](const std::string&) { --left; };
        h.stop = [&] { return left < 0; };
        const RunReport r = cut.run(cut.plan(), h);
        CHECK(r.skipped.empty());
        more = r.stopped;
    }
    CHECK(rounds > 4);
    const auto names = [](const Project& p) {
        std::set<std::string> out;
        for (const auto& [path, text] : p.contents()) {
            out.insert(fs::path(path).lexically_relative(p.dir).generic_string());
        }
        return out;
    };
    CHECK(names(whole) == names(cut));
}

TEST_CASE("a picture stays when its small copy cannot be made", "[cleanup]") {
    const Project p;
    p.still("renders/checks/a.png", 2);
    p.write("renders/checks/walk.mp4", "film", 1);
    p.record("renders/checks/walk.mp4.avgen-render.json", "sequence", {"renders/checks/walk.mp4"}, 1);
    p.write("renders/checks/longer.mp4", "long film", 1);
    p.write("renders/checks/longer2.mp4", "longer film", 1);
    p.journal({{"v", 1}, {"type", "note"}, {"id", "s/n1"}, {"author", "person"}, {"kind", "pin"}, {"text", "here"}, {"status", "sent"}, {"at", Project::day(1)}, {"iteration", "s/task-1"},
               {"anchor", {{"source", "result"}, {"x", 0.1}, {"y", 0.1}, {"output", {{"job", "j"}, {"file", (p.dir / "renders/checks/walk.mp4").string()}, {"frame", 18}, {"clipTime", 0.6}, {"sha256", ""}, {"current", true}}}}}});
    const Plan plan = p.plan(Level::Least);
    REQUIRE(plan.find("renders/checks/a.png")->action == Action::Small);
    REQUIRE(plan.find("renders/checks/walk.mp4")->clipFrames.size() == 1);
    RunHooks h;
    h.smallCopy = [](const fs::path&, const fs::path&) -> Result<void> { return fail("no"); };
    h.clipFrame = [](const fs::path&, double, const fs::path& to) -> Result<void> { std::ofstream{to}; return {}; }; // empty
    CHECK(p.run(plan, h).removed.empty());
    CHECK(p.has("renders/checks/a.png"));
    CHECK(p.has("renders/checks/walk.mp4"));
    CHECK(p.run(plan).smallCopies == 2);
    CHECK_FALSE(p.has("renders/checks/walk.mp4"));
    CHECK(p.has(std::string(kSmallCopies) + "/" + markedCopyName("renders/checks/walk.mp4", 0.6)));
}

TEST_CASE("nothing is removed from a project with a damaged record", "[cleanup]") {
    const Project p;
    p.still("renders/checks/a.png", 1);
    const auto refused = [&] {
        const Plan plan = p.plan(Level::Least);
        CHECK_FALSE(plan.refused.empty());
        CHECK_FALSE(runCleanup(p.dir, plan, Project::hooks()));
        CHECK(p.has("renders/checks/a.png"));
    };
    REQUIRE(p.plan(Level::Least).refused.empty());
    SECTION("a render's") { p.write("renders/checks/b.png.avgen-render.json", "{\"outputs\":", 1); refused(); }
    SECTION("the journal's") { std::ofstream(p.dir / ".avgen/studio/journal.jsonl", std::ios::app) << "{\"type\":\"no"; refused(); }
    SECTION("the project's") { p.write("cave.json", "{", 3); refused(); }
    SECTION("a history copy's") { p.write(".avgen/history/one/cave.json", "{", 1); refused(); }
    SECTION("the asset list's") { p.write("assets/manifest.json", "[]", 1); refused(); }
}

TEST_CASE("a copy whose twin went after the plan stays", "[cleanup]") {
    const Project p;
    const std::string glb = "model";
    p.write("assets/models/rock.glb", glb, 1);
    p.write("art/out/rock.glb", glb, 1);
    p.write("assets/manifest.json", json{{"format", "avgen-project-assets"}, {"version", 2}, {"assets", {{{"id", "asset://project/models/rock.glb"}, {"type", "models"}, {"path", "assets/models/rock.glb"},
                                                                                                             {"size", glb.size()}, {"sha256", sha256Hex(glb)}, {"importedBy", {{"role", "art"}}}}}}}.dump(), 1);
    p.write("cave.scene.json", R"({"asset":"assets/models/rock.glb"})", 3);
    p.journal({{"v", 1}, {"type", "delegation"}, {"id", "s/task-1/toolu_1"}, {"iteration", "s/task-1"}, {"agent", "art"}, {"description", "d"}, {"state", "completed"}, {"at", Project::day(1)},
               {"produced", {{{"path", "art/out/rock.glb"}, {"bytes", glb.size()}, {"sha256", sha256Hex(glb)}}}}});
    const Plan plan = p.plan();
    REQUIRE(plan.find("art/out/rock.glb")->action == Action::Go);
    SECTION("it is there") {
        p.run(plan);
        CHECK_FALSE(p.has("art/out/rock.glb"));
        CHECK(p.has("assets/models/rock.glb"));
    }
    SECTION("it is gone") {
        fs::remove(p.dir / "assets/models/rock.glb");
        p.run(plan);
        CHECK(p.has("art/out/rock.glb"));
    }
    SECTION("it is another file now") {
        p.write("assets/models/rock.glb", "other", 1);
        p.run(plan);
        CHECK(p.has("art/out/rock.glb"));
    }
}

TEST_CASE("an unused model's entry leaves the asset list with its file, also after a crash between the two", "[cleanup]") {
    const Project p;
    const std::string rock = sha256Hex("rock"), tree = sha256Hex("tree");
    p.write("assets/models/rock.glb", "rock", 1);
    p.write("assets/models/tree.glb", "tree", 1);
    p.write("assets/manifest.json", json{{"format", "avgen-project-assets"}, {"version", 2}, {"note", "kept"},
        {"assets", {{{"id", "asset://project/models/rock.glb"}, {"type", "models"}, {"path", "assets/models/rock.glb"}, {"size", 4}, {"sha256", rock}},
                    {{"id", "asset://project/models/tree.glb"}, {"type", "models"}, {"path", "assets/models/tree.glb"}, {"size", 4}, {"sha256", tree}}}}}.dump(), 1);
    Plan plan;
    for (const char* n : {"rock", "tree"}) {
        Item i;
        i.path = std::string("assets/models/") + n + ".glb";
        i.bytes = 4;
        i.action = Action::Go;
        i.sha256 = sha256Hex(n);
        plan.items.push_back(i);
    }
    REQUIRE(noteLeavingAssets(p.dir, plan));
    fs::remove(p.dir / "assets/models/rock.glb"); // ... and Studio ended here, with the tree still to go
    REQUIRE(settleAssetList(p.dir));
    const auto list = assets::readManifest(p.dir);
    REQUIRE(list);
    REQUIRE(list->assets.size() == 1);
    CHECK(list->assets[0].path == "assets/models/tree.glb");
    CHECK(json::parse(p.read("assets/manifest.json"))["note"] == "kept");
    CHECK_FALSE(p.has(".avgen/studio/leaving-assets.json"));

    // A file the person deleted keeps its entry: nothing noted it.
    fs::remove(p.dir / "assets/models/tree.glb");
    REQUIRE(settleAssetList(p.dir));
    CHECK(assets::readManifest(p.dir)->assets.size() == 1);
}

TEST_CASE("a cut-out the reviewer makes is on the list the clean-up reads", "[cleanup]") {
    const Project p;
    p.write("renders/visual-review/crops/look-1.png", "cut", 3);
    REQUIRE(assets::noteStudioFile(p.dir, p.dir / "renders/visual-review/crops/look-1.png"));
    REQUIRE(assets::noteStudioFile(p.dir, p.dir / "cave.json"));
    CHECK_FALSE(assets::noteStudioFile(p.dir, p.base / "elsewhere.png"));
    const auto facts = scanProject(p.dir, {});
    REQUIRE(facts);
    CHECK(facts->problems.empty());
    REQUIRE(facts->made.size() == 2);
    CHECK(facts->made[0].path == "renders/visual-review/crops/look-1.png");
    CHECK(facts->made[0].kind == MadeKind::Crop);
    CHECK(facts->made[0].byStudio);
    CHECK(facts->made[0].sha256 == sha256Hex("cut"));
}

TEST_CASE("a small copy is a JPEG no larger than 1280 pixels, in the picture's own shape and colours", "[cleanup]") {
    const Project p;
    constexpr std::uint32_t w = 2560, h = 720;
    std::vector<std::uint8_t> px(std::size_t{w} * h * 4, 255);
    for (std::size_t i = 0; i < px.size(); i += 4) {
        const bool left = (i / 4) % w < w / 2;
        px[i] = left ? 220 : 20;
        px[i + 1] = 60;
        px[i + 2] = left ? 20 : 220;
    }
    REQUIRE(assets::writePng(p.dir / "a.png", w, h, px));
    REQUIRE(writeSmallCopy(p.dir / "a.png", p.dir / "a.jpg"));
    const auto small = assets::loadImage(p.dir / "a.jpg", true);
    REQUIRE(small);
    CHECK(small->width == 1280);
    CHECK(small->height == 360);
    const auto at = [&](std::uint32_t x, std::uint32_t y, std::size_t c) { return static_cast<int>(small->data[(std::size_t{y} * 1280 + x) * 4 + c]); };
    CHECK(std::abs(at(200, 100, 0) - 220) < 8);
    CHECK(std::abs(at(200, 100, 2) - 20) < 8);
    CHECK(std::abs(at(1100, 100, 0) - 20) < 8);
    CHECK(std::abs(at(1100, 100, 2) - 220) < 8);
    CHECK_FALSE(writeSmallCopy(p.dir / "cave.json", p.dir / "b.jpg"));
}

TEST_CASE("a real clip that goes leaves a picture of each marked moment, from its own frame", "[cleanup][needs-lock]") {
    const Project p;
    constexpr std::uint32_t w = 320, h = 180;
    fs::create_directories(p.dir / "renders/checks");
    assets::VideoSettings s;
    s.width = w;
    s.height = h;
    s.fps = 30.0;
    auto writer = assets::openVideoWriter(p.dir / "renders/checks/walk.mp4", s);
    REQUIRE(writer);
    for (int i = 0; i < 90; ++i) { // three seconds, brighter every frame
        REQUIRE((*writer)->writeFrame(std::vector<std::uint8_t>(std::size_t{w} * h * 4, static_cast<std::uint8_t>(20 + 2 * i))));
    }
    REQUIRE((*writer)->finish());
    p.date(p.dir / "renders/checks/walk.mp4", 1);
    p.record("renders/checks/walk.mp4.avgen-render.json", "sequence", {"renders/checks/walk.mp4"}, 1);
    const std::vector<int> frames{18, 45, 80};
    for (const int f : frames) {
        p.journal({{"v", 1}, {"type", "note"}, {"id", "s/n" + std::to_string(f)}, {"author", "person"}, {"kind", "pin"}, {"text", "here"}, {"status", "sent"}, {"at", Project::day(1)},
                   {"iteration", "s/task-1"},
                   {"anchor", {{"source", "result"}, {"x", 0.1}, {"y", 0.1}, {"output", {{"job", "j"}, {"file", (p.dir / "renders/checks/walk.mp4").string()}, {"frame", f}, {"clipTime", f / 30.0}, {"sha256", ""}, {"current", true}}}}}});
    }
    RunHooks hooks;
    hooks.smallCopy = writeSmallCopy;
    hooks.clipFrame = writeClipFrame;
    CHECK(p.run(p.plan(Level::Least), hooks).smallCopies == 3);
    CHECK_FALSE(p.has("renders/checks/walk.mp4"));
    const auto kept = assets::smallCopiesOf(p.dir, p.dir / "renders/checks/walk.mp4");
    REQUIRE(kept.size() == 3);
    for (std::size_t i = 0; i < 3; ++i) {
        const auto picture = assets::loadImage(kept[i], true);
        REQUIRE(picture);
        INFO(kept[i]);
        CHECK(std::abs(static_cast<int>(picture->data[(std::size_t{h} / 2 * w + w / 2) * 4]) - (20 + 2 * frames[i])) <= 6);
    }
}

namespace {
// The cleaner driven by a made-up clock.
struct Cleaner {
    const Project& p;
    ProjectCleaner::Conditions c;
    std::atomic<int> asked{0};
    ProjectCleaner cleaner;
    explicit Cleaner(const Project& project, RunHooks files = Project::hooks(), bool whole = true,
                     decltype(ProjectCleaner::Hooks::usedElsewhere) used = {})
        : p(project), cleaner({.openState = [this, whole]() -> std::optional<OpenState> {
                                   ++asked;
                                   return whole ? std::optional(OpenState{[] { return std::vector<std::string>{}; }}) : std::nullopt;
                               },
                               .usedElsewhere = std::move(used),
                               .files = std::move(files),
                               .textures = {}}) {
        c.enabled = c.writable = c.quiet = c.saved = true;
        c.project = p.dir;
        cleaner.service(c);
        after(60.0); // the first look, when a project is opened
        settle();
    }
    void after(double seconds) {
        c.now += seconds;
        cleaner.service(c);
    }
    // Until the work at hand has been collected.
    void settle() {
        for (int i = 0; i < 2000 && cleaner.running(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            cleaner.service(c);
        }
        REQUIRE_FALSE(cleaner.running());
    }
};
void oldPictures(const Project& p) {
    for (int n = 1; n <= 3; ++n) {
        for (int i = 0; i < 12; ++i) {
            p.still("renders/checks/r" + std::to_string(n) + "_" + std::to_string(i) + ".png", n);
        }
    }
}
} // namespace

TEST_CASE("the clean-up runs once after a round, when nothing goes on", "[cleanup]") {
    const Project p;
    oldPictures(p);
    Cleaner w(p);
    w.after(60.0);
    CHECK_FALSE(w.cleaner.running()); // no round has ended

    w.c.quiet = false;
    w.cleaner.roundEnded();
    w.after(60.0);
    CHECK_FALSE(w.cleaner.running()); // a render runs
    w.c.quiet = true;
    w.after(1.0);
    w.after(ProjectCleaner::kQuietSeconds - 1.0);
    CHECK_FALSE(w.cleaner.running()); // quiet for too short a time
    w.c.saved = false;
    w.after(5.0);
    CHECK_FALSE(w.cleaner.running()); // unsaved changes
    CHECK(w.asked == 0);
    w.c.saved = true;
    w.after(0.1);
    REQUIRE(w.cleaner.running());
    w.settle();
    const auto report = w.cleaner.takeReport();
    REQUIRE(report);
    CHECK_FALSE(report->removed.empty());
    CHECK(p.has("renders/checks/r3_0.png"));
    w.after(600.0);
    CHECK_FALSE(w.cleaner.running()); // until the next round
}

TEST_CASE("switched off, the clean-up removes nothing, and stops between two files", "[cleanup]") {
    const Project p;
    oldPictures(p);
    SECTION("off from the start") {
        Cleaner w(p);
        w.c.enabled = false;
        const auto before = p.contents();
        w.cleaner.roundEnded();
        w.after(60.0);
        CHECK_FALSE(w.cleaner.running());
        w.c.enabled = true; // counts from the next round
        w.after(60.0);
        CHECK_FALSE(w.cleaner.running());
        CHECK(p.contents() == before);
    }
    SECTION("off while it works") {
        std::atomic<int> looked{0};
        std::atomic<bool> go{false};
        RunHooks h = Project::hooks();
        h.beforeRemoveForTest = [&](const std::string&) {
            if (++looked == 3) {
                while (!go) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
        };
        Cleaner w(p, h);
        w.cleaner.roundEnded();
        w.after(60.0);
        while (looked < 3) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        w.c.enabled = false;
        w.cleaner.service(w.c);
        go = true;
        w.settle();
        const auto report = w.cleaner.takeReport();
        REQUIRE(report);
        CHECK(report->stopped);
        CHECK(report->removed.size() == 2); // the third was looked at and stays
        w.c.enabled = true;
        w.after(60.0);
        CHECK_FALSE(w.cleaner.running());
    }
}

TEST_CASE("a clean-up that is interrupted goes on when it is quiet again, from a new look at the project", "[cleanup]") {
    const Project p;
    oldPictures(p);
    std::atomic<int> looked{0};
    std::atomic<bool> go{false};
    RunHooks h = Project::hooks();
    h.beforeRemoveForTest = [&](const std::string&) {
        if (++looked == 1) {
            while (!go) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
    };
    Cleaner w(p, h);
    w.cleaner.roundEnded();
    w.after(60.0);
    while (looked < 1) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    SECTION("the person edits the scene") {
        ++w.c.state[1];
        w.cleaner.service(w.c);
        go = true;
        w.settle();
        CHECK(w.cleaner.takeReport()->removed.empty());
        w.after(0.1);
        w.settle();
        CHECK_FALSE(w.cleaner.takeReport()->removed.empty());
        CHECK(w.asked == 2);
    }
    SECTION("another project is opened") {
        const Project q;
        w.c.project = q.dir;
        w.cleaner.service(w.c);
        go = true;
        w.settle();
        CHECK_FALSE(w.cleaner.takeReport());
        CHECK(p.has("renders/checks/r1_0.png"));
        w.after(60.0);
        w.settle(); // the first look at the other one
        w.after(60.0);
        CHECK_FALSE(w.cleaner.running());
    }
}

TEST_CASE("the clean-up waits while an undo step cannot be read", "[cleanup]") {
    const Project p;
    oldPictures(p);
    const auto before = p.contents();
    Cleaner w(p, Project::hooks(), false);
    w.cleaner.roundEnded();
    w.after(60.0);
    CHECK_FALSE(w.cleaner.running());
    CHECK(p.contents() == before);
}

// Stands for another copy of AV Gen: a process that waits, with a copy's command line, and the record a copy would write.
class OtherCopy {
public:
    explicit OtherCopy(std::vector<std::string> arguments, const fs::path& program = "/bin/bash") {
        int ends[2];
        REQUIRE(::pipe(ends) == 0);
        ::fcntl(ends[1], F_SETFD, FD_CLOEXEC);
        std::vector<std::string> words{program.string(), "-c", "read x", "avgen"};
        words.insert(words.end(), arguments.begin(), arguments.end());
        std::vector<char*> argv;
        for (std::string& word : words) {
            argv.push_back(word.data());
        }
        argv.push_back(nullptr);
        posix_spawn_file_actions_t files;
        ::posix_spawn_file_actions_init(&files);
        ::posix_spawn_file_actions_adddup2(&files, ends[0], 0);
        REQUIRE(::posix_spawn(&pid_, program.c_str(), &files, nullptr, argv.data(), environ) == 0);
        ::posix_spawn_file_actions_destroy(&files);
        ::close(ends[0]);
        end_ = ends[1];
    }
    ~OtherCopy() { close(); }
    OtherCopy(const OtherCopy&) = delete;
    OtherCopy& operator=(const OtherCopy&) = delete;
    void close() { // its input ends, and so does it
        if (end_ >= 0) {
            ::close(std::exchange(end_, -1));
            ::waitpid(pid_, nullptr, 0);
        }
    }
    void says(const fs::path& records, const std::vector<fs::path>& open) const {
        fs::create_directories(records);
        std::ofstream out(records / "part");
        out << project_use::processStart(pid_) << "\n";
        for (const fs::path& f : open) {
            out << f.string() << "\n";
        }
        out.close();
        fs::rename(records / "part", records / std::to_string(pid_));
    }
    [[nodiscard]] int pid() const { return pid_; }

private:
    pid_t pid_ = 0;
    int end_ = -1;
};

TEST_CASE("the clean-up waits only for a copy that uses the same project", "[cleanup]") {
    const Project p, unrelated, linking, naming;
    oldPictures(p);
    fs::create_directory_symlink(p.dir / "renders", linking.dir / "renders");
    naming.write("cave.json", R"({"scene":"cave.scene.json","song":"../../)" + p.base.filename().string() + R"(/cave/song.wav"})", 3);
    const fs::path records = unrelated.base / "records";
    const auto before = p.contents();

    // Runs one clean-up with this copy running, then says whether it was held.
    const auto held = [&](const OtherCopy& copy) {
        Cleaner w(p, Project::hooks(), true, [&](const fs::path& project) {
            return [users = std::make_shared<ProjectUsers>(project, true, records, [&] { return std::vector{copy.pid()}; })] { return users->any(); };
        });
        w.cleaner.roundEnded();
        w.after(120.0);
        w.settle();
        w.after(120.0); // the first look was held too, or this is the clean-up after it
        w.settle();
        const bool whole = w.cleaner.takeReport().has_value();
        CHECK(whole == (p.contents() != before));
        return !whole;
    };
    const auto project = [](const Project& q) { return (q.dir / "cave.json").string(); };

    SECTION("a copy on another project does not hold it") {
        const OtherCopy copy({"--project", project(unrelated)});
        copy.says(records, {unrelated.dir});
        CHECK_FALSE(held(copy));
    }
    SECTION("a copy with nothing open does not hold it") {
        const OtherCopy copy({});
        copy.says(records, {});
        CHECK_FALSE(held(copy));
    }
    SECTION("an older copy that renders another project does not hold it") {
        CHECK_FALSE(held(OtherCopy({"--render", "--project", project(unrelated)})));
    }
    SECTION("a relay to a running Studio does not hold it") { CHECK_FALSE(held(OtherCopy({"mcp", "--attach", "/tmp/socket"}))); }
    SECTION("a copy on the same project holds it, until it ends") {
        OtherCopy copy({});
        copy.says(records, {p.dir});
        CHECK(held(copy));
        copy.close();
        CHECK_FALSE(held(copy));
    }
    SECTION("a copy on a scene inside the project holds it") {
        const OtherCopy copy({});
        copy.says(records, {p.dir / "scenes"});
        CHECK(held(copy));
    }
    SECTION("a copy whose project links into it holds it") {
        const OtherCopy copy({});
        copy.says(records, {linking.dir});
        CHECK(held(copy));
    }
    SECTION("a copy whose project names a file in it holds it") {
        const OtherCopy copy({});
        copy.says(records, {naming.dir});
        CHECK(held(copy));
    }
    SECTION("a command that is given a file of it holds it") {
        const OtherCopy copy({"call", "asset.inspect", (p.dir / "assets/rock.glb").string()});
        copy.says(records, {});
        CHECK(held(copy));
    }
    SECTION("an older copy that renders it, or a project linking into it, holds it") {
        CHECK(held(OtherCopy({"--render", "--project", project(p)})));
        CHECK(held(OtherCopy({"--render", "--project", project(linking)})));
    }
    SECTION("an older window, which does not say what it has open, holds it") {
        CHECK(held(OtherCopy({"--project", project(unrelated)})));
        CHECK(held(OtherCopy({})));
    }
    SECTION("a record left by a process that ended says nothing about the one that has its number now") {
        const OtherCopy copy({"--render", "--project", project(unrelated)});
        fs::create_directories(records);
        std::ofstream(records / std::to_string(copy.pid())) << "12345\n" << p.dir.string() << "\n";
        CHECK_FALSE(held(copy));
    }
}

TEST_CASE("a copy that opens the project partway stops the clean-up before the next file", "[cleanup]") {
    const Project p, unrelated;
    oldPictures(p);
    const fs::path records = p.base / "records";
    const OtherCopy copy({});
    copy.says(records, {unrelated.dir});
    std::atomic<int> looked{0};
    RunHooks h = Project::hooks();
    h.beforeRemoveForTest = [&](const std::string&) {
        if (++looked == 3) {
            copy.says(records, {unrelated.dir, p.dir});
        }
    };
    Cleaner w(p, h, true, [&](const fs::path& project) {
        return [users = std::make_shared<ProjectUsers>(project, true, records, [&] { return std::vector{copy.pid()}; })] { return users->any(); };
    });
    w.cleaner.roundEnded();
    w.after(60.0);
    w.settle();
    const auto report = w.cleaner.takeReport();
    REQUIRE(report);
    CHECK(report->stopped);
    CHECK(report->removed.size() == 2); // the third was looked at and stays
    copy.says(records, {unrelated.dir});
    w.after(10.0);
    CHECK_FALSE(w.cleaner.running()); // asked again after a minute
    w.after(60.0);
    w.settle();
    const auto rest = w.cleaner.takeReport();
    REQUIRE(rest);
    CHECK_FALSE(rest->stopped);
    CHECK(rest->removed.size() > 2);
}

TEST_CASE("a copy says which folders it has open, and only programs named avgen are copies", "[cleanup]") {
    const Project p, q;
    const fs::path records = p.base / "records";
    fs::create_directories(records);
    std::ofstream(records / "99999999") << "1\n";
    project_use::announce(records);
    CHECK_FALSE(fs::exists(records / "99999999")); // of a process that has ended
    const auto open = [&] { return project_use::recordOf(::getpid(), records).value(); };
    const auto held = open().size(); // by whatever else this program has open
    {
        const project_use::Hold one(p.dir);
        project_use::Hold two(p.dir / "../cave");
        CHECK(open().size() == held + 1);
        two = project_use::Hold(q.dir);
        CHECK(std::ranges::count(open(), p.dir) == 1);
        CHECK(std::ranges::count(open(), q.dir) == 1);
        project_use::OpenPath file;
        file = q.dir / "cave.json";
        two = {};
        CHECK(std::ranges::count(open(), q.dir) == 1);
        file.clear();
        CHECK(std::ranges::count(open(), q.dir) == 0);
    }
    CHECK(open().size() == held);

    fs::copy_file("/bin/bash", p.base / "avgen");
    const OtherCopy copy({}, p.base / "avgen"), other({});
    const auto copies = runningCopies();
    CHECK(std::ranges::count(copies, copy.pid()) == 1);
    CHECK(std::ranges::count(copies, other.pid()) == 0);
}

TEST_CASE("a question after a round does not make the round an old one", "[cleanup]") {
    const Project p;
    oldPictures(p);
    // Create gives a question the number of the round to come.
    const auto ask = [&](int day, json outcome) {
        p.journal({{"v", 1}, {"type", "iteration"}, {"id", "s/q" + std::to_string(day)}, {"n", 4}, {"request", "why is it dark?"}, {"at", Project::day(day)}});
        outcome.update({{"v", 1}, {"type", "outcome"}, {"iteration", "s/q" + std::to_string(day)}, {"state", "completed"}, {"at", Project::day(day)}});
        p.journal(outcome);
    };
    const Plan before = p.plan();
    ask(4, {{"summary", "The sun is low."}});
    const Plan after = p.plan();
    CHECK(after.round == 3);
    CHECK(after.find("renders/checks/r3_0.png")->action == Action::Keep);
    for (std::size_t i = 0; i < before.items.size(); ++i) {
        INFO(before.items[i].path);
        CHECK(after.items[i].action == before.items[i].action);
    }
    SECTION("one that rendered is a round") {
        ask(5, {{"transaction", {{"affected", {{"jobs", {"job-9"}}}}}}});
        CHECK(p.plan().round == 4);
    }
    SECTION("one an agent worked on is a round") {
        ask(5, {{"byAgent", {{"art", {{"toolCalls", 2}}}}}});
        CHECK(p.plan().round == 4);
    }
    SECTION("one that changed the scene is a round") {
        ask(5, {{"transaction", {{"changedTargets", {"camera/fov"}}}}});
        CHECK(p.plan().round == 4);
    }
}

TEST_CASE("a clean-up that is due says why it has not begun", "[cleanup]") {
    const Project p;
    oldPictures(p);
    Cleaner w(p);
    CHECK(w.cleaner.waiting().empty()); // none is due
    w.cleaner.roundEnded();
    w.c.quiet = false;
    w.c.busyWith = "a render or another job is running";
    w.after(1.0);
    CHECK(w.cleaner.waiting() == "a render or another job is running");
    w.c.quiet = true;
    w.c.busyWith = {};
    w.after(1.0);
    CHECK(w.cleaner.waiting() == "waiting for a quiet moment");
    w.c.saved = false;
    w.after(60.0);
    CHECK(w.cleaner.waiting() == "waiting for the project to be saved");
    w.c.saved = true;
    w.after(0.1);
    CHECK(w.cleaner.waiting() == "starting");
    w.settle();
    w.after(0.1);
    CHECK(w.cleaner.waiting().empty());
}

TEST_CASE("a project whose history cannot be read says that its clean-up is paused", "[cleanup]") {
    const Project p;
    oldPictures(p);
    {
        const Cleaner w(p);
        CHECK(w.cleaner.paused().empty());
    }
    std::ofstream(p.dir / ".avgen/studio/journal.jsonl", std::ios::app) << "{\"type\":\"iterat\n";
    const auto before = p.contents();
    Cleaner w(p);
    CHECK(w.cleaner.paused() == "Clean-up is paused for this project: part of its history can't be read.");
    w.cleaner.roundEnded();
    w.after(60.0);
    w.settle();
    CHECK(p.contents() == before);
}

TEST_CASE("frames the person asked an agent for stay", "[cleanup]") {
    const Project p;
    for (const char* folder : {"wanted", "check"}) {
        const std::string d = std::string("renders/") + folder;
        p.write(d + "/frame_000000.png", folder, 1);
        p.record(d + "/avgen-render.json", "sequence", {d + "/frame_000000.png"}, 1);
    }
    json record = json::parse(p.read("renders/wanted/avgen-render.json"));
    record["request"]["deliverFrames"] = true;
    p.write("renders/wanted/avgen-render.json", record.dump(), 1);
    CHECK(p.plan(Level::Least).find("renders/wanted/frame_000000.png")->action == Action::Keep);
    CHECK(p.plan(Level::Least).find("renders/check/frame_000000.png")->action == Action::Go);
}

TEST_CASE("a clip is as long as the frames it holds, and a check at the live picture's quality is no final", "[cleanup]") {
    const Project p;
    for (const char* name : {"whole", "stopped", "check"}) {
        const std::string clip = std::string("renders/checks/") + name + ".mp4";
        p.write(clip, name, 1);
        p.record(clip + ".avgen-render.json", "sequence", {clip}, 1);
        json r = json::parse(p.read(clip + ".avgen-render.json"));
        r["request"].update({{"fps", 30.0}, {"width", 1920}, {"height", 1080}, {"tier", nullptr}, {"view", "full"}});
        r["provenance"]["render"] = {{"tier", std::string(name) == "check" ? "realtime" : "offline"}};
        r["frameHashes"] = std::vector<std::string>(std::string(name) == "stopped" ? 15 : 60, "0");
        p.write(clip + ".avgen-render.json", r.dump(), 1);
    }
    const auto facts = scanProject(p.dir, {});
    REQUIRE(facts);
    std::map<std::string, Made> made;
    for (const Made& m : facts->made) {
        made[fs::path(m.path).stem().string()] = m;
    }
    CHECK(made["whole"].seconds == 2.0);
    CHECK(made["stopped"].seconds == 0.5);
    CHECK(made["whole"].pixels == 1920 * 1080);
    CHECK(made["whole"].final);
    CHECK_FALSE(made["check"].final);
}

TEST_CASE("what a JSON file kept under art names stays", "[cleanup]") {
    const Project p;
    std::vector<std::string> made;
    const auto agent = [&](const std::string& path) {
        p.write(path, "made " + path, 1);
        made.push_back(path);
    };
    for (const char* f : {"art/work/hero/staffed.glb", "art/work/hero/maps/hero_height.png", "art/work/hero/hero_painter.obj",
                          "art/work/hero/spare.obj", "art/work/walk/frame_000001.png", "art/work/other/frame_000002.png"}) {
        agent(f);
    }
    p.record("art/work/record.avgen-render.json", "capture", made, 1);
    p.write("art/characters/hero/character.json", R"({"version":1,"model":"art/work/hero/staffed.glb"})", 1);
    p.write("art/work/hero/maps/handoff.json", R"({"maps":["art/work/hero/maps/hero_height.png"],"mesh":"../hero_painter.obj"})", 1);
    p.write("art/work/walk/plan.json", R"({"pattern":"frame_{:06d}.png"})", 1); // the frames beside it, not every frame
    const Plan plan = p.plan(Level::Least);
    REQUIRE(plan.refused.empty());
    for (const char* f : {"art/work/hero/staffed.glb", "art/work/hero/maps/hero_height.png", "art/work/hero/hero_painter.obj", "art/work/walk/frame_000001.png"}) {
        INFO(f);
        REQUIRE(plan.find(f) != nullptr);
        CHECK(plan.find(f)->action == Action::Keep);
    }
    for (const char* f : {"art/work/hero/spare.obj", "art/work/other/frame_000002.png"}) {
        INFO(f);
        CHECK(plan.find(f)->action == Action::Go);
    }
}
