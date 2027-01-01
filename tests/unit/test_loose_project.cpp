// ADR-3457: a project file lying loose in the home folder, Downloads, ... AV Gen looks for what belongs to it beside the
// file and in the folders it makes in a project, never through everything else the person has there. Real folders, with a
// made-up home.

#include "api/project_places.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "app/project_cleaner.hpp"
#include "app/project_users.hpp"
#include "assets/image.hpp"
#include "core/hash.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <thread>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;
namespace cleanup = avgen::app::cleanup;

namespace {

void put(const fs::path& file, const std::string& text) {
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << text;
}
void png(const fs::path& file) {
    fs::create_directories(file.parent_path());
    REQUIRE(assets::writePng(file, 4, 4, std::vector<std::uint8_t>(64, 200)).has_value());
}
// A sky picture, small: what a project can name.
void sky(const fs::path& file) { put(file, "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 2 +X 4\n" + std::string(32, '\x80')); }
// A picture Studio's agent rendered, with its record.
void rendered(const fs::path& file) {
    const std::string text = "picture " + file.filename().string();
    put(file, text);
    put(file.string() + ".avgen-render.json",
        json{{"format", "avgen-render"}, {"version", 1}, {"id", "s/" + file.filename().string()}, {"kind", "capture"},
             {"created", "2026-01-01T09:00:00Z"}, {"finished", "2026-01-01T09:00:00Z"},
             {"outputs", {{{"path", file.filename().string()}, {"bytes", text.size()}, {"sha256", sha256Hex(text)}}}},
             {"request", {{"start", 0.0}, {"end", 0.04}}},
             {"provenance", {{"actor", {{"role", "art"}}}, {"session", {{"client", {{"kind", "studio-agent"}}}}}}}}
            .dump());
    for (const fs::path& p : {file, fs::path(file.string() + ".avgen-render.json")}) {
        fs::last_write_time(p, std::chrono::file_clock::from_sys(std::chrono::sys_days(std::chrono::year(2026) / 1 / 1) + std::chrono::hours(9)));
    }
}

struct Home {
    fs::path home = fs::canonical(fs::temp_directory_path()) / ("avgen_loose_" + std::to_string(::getpid())) / "home";
    std::string before = std::getenv("HOME") != nullptr ? std::getenv("HOME") : "";
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> session;

    Home() {
        fs::remove_all(home.parent_path());
        for (const char* d : {"Desktop", "Documents", "Downloads", "Music", "Pictures"}) {
            fs::create_directories(home / d);
        }
        ::setenv("HOME", home.c_str(), 1);
        rendered(home / "Pictures" / "theirs.png");
        rendered(home / "Shows" / "Other" / "renders" / "others.png");
        png(home / "Pictures" / "holiday.png");
        png(home / "holiday2.png");
        put(home / "Shows" / "Other" / "Other.json", R"({"format":"avgen-project","version":3})");
    }
    ~Home() {
        session.reset();
        ::setenv("HOME", before.c_str(), 1);
        std::error_code ec;
        fs::remove_all(home.parent_path(), ec);
    }
    // A project loose in `folder`, open in a session of the person's.
    void open(const fs::path& folder, const fs::path& environment = {}) {
        engine.newComposition();
        if (!environment.empty()) {
            const auto loaded = engine.loadEnvironment(environment);
            INFO((loaded ? std::string() : loaded.error().message));
            REQUIRE(loaded);
        }
        REQUIRE(engine.saveComposition(folder / "Loose.scene.json").has_value());
        REQUIRE(engine.saveProject(folder / "Loose.json").has_value());
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "person", "1"};
        o.permissions.openProjectFolder = true;
        o.permissions.writeRoots = {home.parent_path()};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        session = std::move(*made);
        session->pump();
    }
    std::vector<std::string> names(const std::string& tool, const json& args, const char* list, const char* key) {
        const api::CallResult r = session->call(tool, args);
        INFO(r.toWire().dump());
        REQUIRE(r.success);
        std::vector<std::string> out;
        for (const json& i : r.result.at(list)) {
            out.push_back(fs::path(i.at(key).get<std::string>()).lexically_relative(home).generic_string());
        }
        std::sort(out.begin(), out.end());
        return out;
    }
    std::vector<std::string> outputs(const fs::path& under) {
        const api::CallResult r = session->call("output.list", json{{"limit", 200}, {"under", under.string()}});
        INFO(r.toWire().dump());
        REQUIRE(r.success);
        std::vector<std::string> out;
        for (const json& o : r.result.at("outputs")) {
            for (const json& f : o.at("files")) {
                out.push_back(fs::path(f.at("path").get<std::string>()).lexically_relative(home).generic_string());
            }
        }
        std::sort(out.begin(), out.end());
        return out;
    }
};

using Names = std::vector<std::string>;

std::map<std::string, std::uintmax_t> tree(const fs::path& dir) {
    std::map<std::string, std::uintmax_t> out;
    for (const auto& e : fs::recursive_directory_iterator(dir)) {
        if (e.is_regular_file()) {
            out[e.path().string()] = e.file_size();
        }
    }
    return out;
}

} // namespace

TEST_CASE("The places of a project: its folder, or in a shared folder only the ones AV Gen makes", "[adr3457][api]") {
    Home h;
    const fs::path own = h.home / "Shows" / "Mine";
    fs::create_directories(own / "anything");
    CHECK(api::projectPlaces(own) == std::vector<fs::path>{own});
    fs::create_directories(h.home / "renders");
    fs::create_directories(h.home / "art");
    fs::create_directory_symlink(h.home / "Pictures", h.home / "assets"); // a link is not entered
    CHECK(api::projectPlaces(h.home) == std::vector<fs::path>{h.home / "art", h.home / "renders"});
    CHECK(api::projectPlaces(h.home / "Downloads").empty());
    CHECK(api::projectPlaces({}).empty());
}

TEST_CASE("Finished renders of a loose project: beside it and in its renders, nothing of the person's other folders",
          "[adr3457][api]") {
    Home h;
    h.open(h.home);
    rendered(h.home / "renders" / "view" / "view-0001.png");
    rendered(h.home / "beside.png");
    rendered(h.home / "assets" / "not-a-render.png");
    CHECK(h.outputs(h.home) == Names{"beside.png", "renders/view/view-0001.png"});
    // A project in a folder of its own is looked through as before.
    const fs::path own = h.home / "Shows" / "Mine";
    rendered(own / "step2" / "a.png");
    CHECK(h.outputs(own) == Names{"Shows/Mine/step2/a.png"});
}

TEST_CASE("The Assets list of a loose project: its own folders and the files it names", "[adr3457][api][assets]") {
    Home h;
    sky(h.home / "named.hdr");
    sky(h.home / "holiday3.hdr");
    png(h.home / "assets" / "textures" / "own.png");
    h.open(h.home, h.home / "named.hdr");
    const Names found = h.names("asset.list", json{{"source", "project"}, {"limit", 200}}, "assets", "path");
    INFO(json(found).dump());
    CHECK(std::ranges::find(found, "assets/textures/own.png") != found.end());
    CHECK(std::ranges::find(found, "named.hdr") != found.end());
    CHECK(std::ranges::none_of(found, [](const std::string& f) { return f.starts_with("Pictures/") || f.starts_with("Shows/") || f.starts_with("holiday"); }));
}

TEST_CASE("A missing file of a loose project is looked for beside it and in its folders, not in the person's", "[adr3457]") {
    for (const bool inPlace : {false, true}) {
        INFO("in the project's own folder: " << inPlace);
        Home h;
        sky(h.home / "sky.hdr");
        h.open(h.home, h.home / "sky.hdr");
        h.session.reset();
        const fs::path to = inPlace ? h.home / "assets" / "textures" / "sky.hdr" : h.home / "Pictures" / "sky.hdr";
        fs::create_directories(to.parent_path());
        fs::rename(h.home / "sky.hdr", to);
        app::Engine again{app::EngineMode::Offline};
        REQUIRE(again.loadProject(h.home / "Loose.json").has_value());
        const auto files = again.referencedFiles();
        CHECK((std::ranges::find(files, to) != files.end()) == inPlace);
    }
}

TEST_CASE("A loose project is never cleaned up, and another copy's loose project is not searched", "[adr3457][cleanup]") {
    Home h;
    h.open(h.home);
    h.session.reset();
    for (int n = 1; n <= 4; ++n) {
        put(h.home / ".avgen" / "studio" / "journal.jsonl", [&] {
            std::string all;
            for (int k = 1; k <= n; ++k) {
                all += json{{"v", 1}, {"type", "iteration"}, {"id", fmt::format("s/task-{}", k)}, {"n", k}, {"request", "go"},
                            {"at", fmt::format("2026-01-0{}T08:00:00Z", k)}}.dump() + "\n";
            }
            return all;
        }());
    }
    for (int n = 0; n < 8; ++n) {
        rendered(h.home / "renders" / "checks" / fmt::format("old{}.png", n));
    }
    // What the clean-up itself would do here: only in the project's own folders, never another project's renders.
    {
        auto facts = cleanup::scanProject(h.home, {});
        REQUIRE(facts);
        cleanup::LinkCache cache;
        const auto plan = cleanup::planProject(h.home, *facts, cleanup::Level::Least, cache);
        REQUIRE(plan);
        int going = 0;
        for (const cleanup::Item& i : plan->items) {
            if (i.action != cleanup::Action::Keep) {
                ++going;
                CHECK(i.path.starts_with("renders/"));
            }
        }
        CHECK(going > 0); // so the next part is not empty
    }
    const auto before = tree(h.home);
    cleanup::ProjectCleaner::Hooks hooks;
    hooks.openState = [] { return std::optional(cleanup::OpenState{[] { return std::vector<std::string>{}; }}); };
    hooks.files.smallCopy = [](const fs::path&, const fs::path& to) -> Result<void> { put(to, "small"); return {}; };
    cleanup::ProjectCleaner cleaner(std::move(hooks));
    cleanup::ProjectCleaner::Conditions c;
    c.enabled = c.writable = c.quiet = c.saved = true;
    c.level = cleanup::Level::Least;
    c.project = h.home;
    bool ran = false;
    for (int i = 0; i < 400; ++i) {
        c.now += 5.0;
        cleaner.service(c);
        if (i == 3) {
            cleaner.roundEnded();
        }
        ran = ran || cleaner.running();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK_FALSE(ran);
    CHECK(tree(h.home) == before);
    CHECK(cleaner.paused() == "Clean-up is paused: this project needs a folder of its own.");

    // Another copy has a project loose in Downloads: nothing in there is opened to learn what it uses, so it counts as used.
    const fs::path mine = h.home / "Shows" / "Mine";
    fs::create_directories(mine);
    CHECK(cleanup::leadsInto(h.home / "Downloads", mine));
    CHECK_FALSE(cleanup::leadsInto(h.home / "Shows" / "Other", mine));
}
