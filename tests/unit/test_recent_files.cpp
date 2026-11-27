#include "app/recent_files.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

using namespace avgen;
using avgen::app::RecentFiles;
using Catch::Matchers::ContainsSubstring;
namespace fs = std::filesystem;

namespace {
// A fresh, empty scratch directory per test case.
struct TempDir {
    fs::path root;
    TempDir()
        : root(fs::temp_directory_path() / "avgen_recent_files_test") {
        fs::remove_all(root);
        fs::create_directories(root);
    }
    ~TempDir() { fs::remove_all(root); }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
};

fs::path touch(const fs::path& path) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path);
    out << "{}\n";
    return path;
}
} // namespace

namespace {
// The paths, in order, for the CHECKs below.
std::vector<fs::path> paths(const RecentFiles& recent) {
    std::vector<fs::path> out;
    for (const auto& e : recent.entries()) {
        out.push_back(e.path);
    }
    return out;
}
} // namespace

TEST_CASE("Recent files: opening normalises, moves to front, dedupes and trims", "[recent_files]") {
    TempDir tmp;
    RecentFiles recent(tmp.root / "recent.json", 3);
    CHECK(recent.storeFile() == tmp.root / "recent.json");
    CHECK(recent.maxEntries() == 3);
    CHECK(recent.entries().empty());

    const fs::path a = tmp.root / "a.json";
    const fs::path b = tmp.root / "b.json";
    const fs::path c = tmp.root / "c.json";
    const fs::path e = tmp.root / "e.json";
    recent.opened(a, 100);
    recent.opened(b, 200);
    REQUIRE(recent.entries().size() == 2);
    CHECK(recent.entries()[0].path == b.lexically_normal()); // newest first
    CHECK(recent.entries()[0].lastOpened == 200);
    CHECK(recent.entries()[1].path == a.lexically_normal());
    CHECK(recent.entries()[1].lastOpened == 100);

    // The same file spelled differently is one entry and moves to the front, with the new time.
    recent.opened(tmp.root / "sub" / ".." / "a.json", 300);
    REQUIRE(recent.entries().size() == 2);
    CHECK(recent.entries()[0].path == a.lexically_normal());
    CHECK(recent.entries()[0].lastOpened == 300);
    CHECK(recent.entries()[1].path == b.lexically_normal());
    for (const auto& entry : recent.entries()) {
        CHECK(entry.path.is_absolute());
        CHECK(entry.path == entry.path.lexically_normal());
    }

    // A relative path becomes absolute (relative to the current directory).
    recent.opened("relative.json", 400);
    REQUIRE(recent.entries().size() == 3);
    CHECK(recent.entries()[0].path == (fs::current_path() / "relative.json").lexically_normal());

    // Over the limit: the oldest entry drops off.
    recent.opened(c, 500);
    recent.opened(e, 600);
    CHECK(paths(recent) ==
          std::vector<fs::path>{e.lexically_normal(), c.lexically_normal(),
                                (fs::current_path() / "relative.json").lexically_normal()});

    recent.opened("", 700); // ignored
    CHECK(recent.entries().size() == 3);
}

TEST_CASE("Recent files: remove and clear", "[recent_files]") {
    TempDir tmp;
    RecentFiles recent(tmp.root / "recent.json");
    const fs::path a = tmp.root / "a.json";
    const fs::path b = tmp.root / "b.json";
    recent.opened(a, 1);
    recent.opened(b, 2);
    recent.setLastWorkspace(a, "create");
    CHECK_FALSE(recent.remove(tmp.root / "missing.json"));
    CHECK(recent.remove(tmp.root / "x" / ".." / "a.json")); // normalised before matching
    CHECK(paths(recent) == std::vector<fs::path>{b.lexically_normal()});
    CHECK_FALSE(recent.lastWorkspace(a).has_value()); // removing forgets where it was left
    CHECK_FALSE(recent.remove(a));
    recent.clear();
    CHECK(recent.entries().empty());
}

TEST_CASE("Recent files: save creates parent directories and load round-trips", "[recent_files]") {
    TempDir tmp;
    const fs::path store = tmp.root / "nested" / "deeper" / "recent.json";
    const fs::path a = tmp.root / "a.json";
    const fs::path b = tmp.root / "b.json";
    {
        RecentFiles recent(store, 5);
        recent.opened(a, 1764200000);
        recent.opened(b, 1764200100);
        recent.setLastWorkspace(a, "inspect");
        REQUIRE(recent.save().has_value());
    }
    REQUIRE(fs::exists(store));
    {
        std::ifstream in(store);
        const nlohmann::json doc = nlohmann::json::parse(in, nullptr, false);
        REQUIRE(doc.is_object());
        CHECK(doc["format"] == "avgen-recent");
        CHECK(doc["version"] == 2);
        REQUIRE(doc["entries"].is_array());
        REQUIRE(doc["entries"].size() == 2);
        CHECK(doc["entries"][0]["path"] == b.lexically_normal().string());
        CHECK(doc["entries"][0]["lastOpened"] == 1764200100);
        CHECK(doc["entries"][1]["path"] == a.lexically_normal().string());
        REQUIRE(doc["workspaces"].size() == 1);
        CHECK(doc["workspaces"][0]["workspace"] == "inspect");
    }
    RecentFiles loaded(store, 5);
    REQUIRE(loaded.load().has_value());
    CHECK(paths(loaded) == std::vector<fs::path>{b.lexically_normal(), a.lexically_normal()});
    CHECK(loaded.entries()[1].lastOpened == 1764200000);
    CHECK(loaded.lastWorkspace(a) == "inspect");

    // A smaller limit at load time trims the stored list, but not the workspace memory.
    RecentFiles smaller(store, 1);
    REQUIRE(smaller.load().has_value());
    CHECK(paths(smaller) == std::vector<fs::path>{b.lexically_normal()});
    CHECK(smaller.lastWorkspace(a) == "inspect");
}

TEST_CASE("Recent files: a version 1 list loads, with no times, and saves as version 2", "[recent_files]") {
    TempDir tmp;
    const fs::path store = tmp.root / "recent.json";
    {
        std::ofstream out(store);
        out << R"({"format":"avgen-recent","version":1,"entries":["/x/a.json","/x/b.json","/x/a.json"]})";
    }
    RecentFiles recent(store);
    REQUIRE(recent.load().has_value());
    CHECK(paths(recent) == std::vector<fs::path>{"/x/a.json", "/x/b.json"});
    CHECK_FALSE(recent.entries()[0].lastOpened.has_value());
    REQUIRE(recent.save().has_value());
    std::ifstream in(store);
    const nlohmann::json doc = nlohmann::json::parse(in, nullptr, false);
    CHECK(doc["version"] == 2);
    CHECK_FALSE(doc["entries"][0].contains("lastOpened"));
}

TEST_CASE("Recent files: a missing store file loads as an empty list", "[recent_files]") {
    TempDir tmp;
    RecentFiles recent(tmp.root / "does-not-exist" / "recent.json");
    recent.opened(tmp.root / "stale.json", 1);
    REQUIRE(recent.load().has_value());
    CHECK(recent.entries().empty());
}

TEST_CASE("Recent files: a malformed store is an error and leaves entries alone", "[recent_files]") {
    TempDir tmp;
    const fs::path store = tmp.root / "recent.json";
    const fs::path keep = tmp.root / "keep.json";

    auto check = [&](const std::string& content, const char* what) {
        INFO(what);
        {
            std::ofstream out(store);
            out << content;
        }
        RecentFiles recent(store);
        recent.opened(keep, 1);
        auto result = recent.load();
        CHECK_FALSE(result.has_value());
        REQUIRE(recent.entries().size() == 1);
        CHECK(recent.entries()[0].path == keep.lexically_normal());
    };
    check("{ not json", "invalid JSON");
    check("[]", "not an object");
    check(R"({"format":"avgen-project","version":1,"entries":[]})", "wrong format");
    check(R"({"format":"avgen-recent","entries":[]})", "missing version");
    check(R"({"format":"avgen-recent","version":3,"entries":[]})", "newer version");
    check(R"({"format":"avgen-recent","version":2})", "missing entries");
    check(R"({"format":"avgen-recent","version":2,"entries":{}})", "entries not an array");
    check(R"({"format":"avgen-recent","version":1,"entries":["/x", 3]})", "v1 entry not a string");
    check(R"({"format":"avgen-recent","version":2,"entries":["/x"]})", "v2 entry not an object");
    check(R"({"format":"avgen-recent","version":2,"entries":[{"path":"/x","lastOpened":"today"}]})", "bad time");
    check(R"({"format":"avgen-recent","version":2,"entries":[],"workspaces":{}})", "workspaces not an array");
    check(R"({"format":"avgen-recent","version":2,"entries":[],"workspaces":[{"path":"/x"}]})", "no workspace");

    {
        std::ofstream out(store);
        out << R"({"format":"avgen-recent","version":3,"entries":[]})";
    }
    RecentFiles recent(store);
    auto result = recent.load();
    REQUIRE_FALSE(result.has_value());
    CHECK_THAT(result.error().message, ContainsSubstring("version"));
}

TEST_CASE("Recent files: an entry whose file is missing is kept and marked missing", "[recent_files]") {
    // ADR-2270: a project on an unplugged drive must not vanish from the list.
    TempDir tmp;
    const fs::path store = tmp.root / "recent.json";
    const fs::path present = touch(tmp.root / "present.json");
    const fs::path gone = tmp.root / "gone.json";
    RecentFiles recent(store);
    recent.opened(gone, 1);
    recent.opened(present, 2);
    REQUIRE(recent.entries().size() == 2);
    CHECK(RecentFiles::presence(recent.entries()[0]) == app::RecentPresence::Present);
    CHECK(RecentFiles::presence(recent.entries()[1]) == app::RecentPresence::Missing);
    CHECK(recent.presentPaths() == std::vector<fs::path>{present.lexically_normal()});

    // ...and survives a save and a load.
    REQUIRE(recent.save().has_value());
    RecentFiles again(store);
    REQUIRE(again.load().has_value());
    REQUIRE(again.entries().size() == 2);
    CHECK(RecentFiles::presence(again.entries()[1]) == app::RecentPresence::Missing);

    // The file comes back (the drive is plugged in): present again, with nothing to do.
    touch(gone);
    CHECK(RecentFiles::presence(again.entries()[1]) == app::RecentPresence::Present);
    // A folder is not a project file.
    fs::create_directories(tmp.root / "folder.json");
    CHECK(RecentFiles::presence(app::RecentEntry{tmp.root / "folder.json", {}}) == app::RecentPresence::Missing);
}

TEST_CASE("Recent files: Locate moves a missing entry in place, with its time and workspace", "[recent_files]") {
    TempDir tmp;
    RecentFiles recent(tmp.root / "recent.json");
    const fs::path a = tmp.root / "a.json";
    const fs::path b = tmp.root / "b.json";
    const fs::path moved = tmp.root / "elsewhere" / "a.json";
    recent.opened(a, 10);
    recent.opened(b, 20);
    recent.setLastWorkspace(a, "edit");

    CHECK_FALSE(recent.relocate(tmp.root / "never.json", moved));
    REQUIRE(recent.relocate(a, moved));
    CHECK(paths(recent) == std::vector<fs::path>{b.lexically_normal(), moved.lexically_normal()});
    CHECK(recent.entries()[1].lastOpened == 10);
    CHECK(recent.lastWorkspace(moved) == "edit");
    CHECK_FALSE(recent.lastWorkspace(a).has_value());

    // Locating onto a path that is already listed merges the two: one entry, in the located one's place.
    recent.setLastWorkspace(b, "render");
    REQUIRE(recent.relocate(moved, b));
    CHECK(paths(recent) == std::vector<fs::path>{b.lexically_normal()});
    CHECK(recent.entries()[0].lastOpened == 10);
    CHECK(recent.lastWorkspace(b) == "edit");
}

TEST_CASE("Recent files: the last workspace is remembered per project, newest first, capped", "[recent_files]") {
    TempDir tmp;
    RecentFiles recent(tmp.root / "recent.json", 2);
    CHECK_FALSE(recent.lastWorkspace(tmp.root / "p.json").has_value());
    recent.setLastWorkspace(tmp.root / "p.json", "create");
    recent.setLastWorkspace(tmp.root / "sub" / ".." / "p.json", "inspect"); // the same project
    CHECK(recent.lastWorkspace(tmp.root / "p.json") == "inspect");
    recent.setLastWorkspace(tmp.root / "q.json", ""); // ignored
    CHECK_FALSE(recent.lastWorkspace(tmp.root / "q.json").has_value());
    for (std::size_t i = 0; i < RecentFiles::kMaxWorkspaces + 5; ++i) {
        recent.setLastWorkspace(tmp.root / ("n" + std::to_string(i) + ".json"), "edit");
    }
    // The oldest memories go first; it is independent of the (smaller) recent list.
    CHECK_FALSE(recent.lastWorkspace(tmp.root / "p.json").has_value());
    CHECK(recent.lastWorkspace(tmp.root / "n104.json") == "edit");
    CHECK_FALSE(recent.lastWorkspace(tmp.root / "n4.json").has_value());
    CHECK(recent.lastWorkspace(tmp.root / "n5.json") == "edit");
}
