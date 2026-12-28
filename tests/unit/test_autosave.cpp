// ADR-3351: the autosave's rules with no engine: when it writes, what it keeps, and that a project file and its scene
// file are never left half replaced. Temporary folders only.

#include "app/autosave.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <algorithm>
#include <csignal>
#include <fstream>
#include <sys/wait.h>
#include <thread>
#include <iterator>
#include <unistd.h>

using namespace avgen::app::autosave;
namespace fs = std::filesystem;

namespace {

struct Folder {
    fs::path path;
    explicit Folder(const std::string& name)
        : path(fs::temp_directory_path() / ("avgen_autosave_" + name + "_" + std::to_string(::getpid()))) {
        fs::remove_all(path);
        fs::create_directories(path);
        path = fs::canonical(path);
    }
    ~Folder() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void put(const fs::path& file, const std::string& text) { std::ofstream(file) << text; }
std::string read(const fs::path& file) {
    std::ifstream in(file);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

Facts due() {
    Facts f;
    f.now = 1000.0;
    f.revision = 2;
    f.written = 1;
    f.dirty = true;
    f.hasFile = true;
    f.writable = true;
    return f;
}

} // namespace

TEST_CASE("autosave writes on the interval, only what changed, and never under a hand or a show", "[autosave]") {
    CHECK(decide(due()) == Action::Save);
    const auto with = [](auto change) {
        Facts f = due();
        change(f);
        return decide(f);
    };
    CHECK(with([](Facts& f) { f.enabled = false; }) == Action::Nothing);
    CHECK(with([](Facts& f) { f.lastWrite = 800.0; }) == Action::Nothing);
    CHECK(with([](Facts& f) { f.written = f.revision; }) == Action::Nothing);
    CHECK(with([](Facts& f) { f.dirty = false; }) == Action::Nothing);
    CHECK(with([](Facts& f) { f.show = true; }) == Action::Nothing);
    // now is past due by more than the two minutes a quiet moment is waited for; `soon` is just past due
    const auto soon = [&](auto change) {
        return with([&](Facts& f) {
            f.lastWrite = f.now - f.intervalSeconds - 10.0;
            change(f);
        });
    };
    const auto late = [&](auto change) {
        return with([&](Facts& f) {
            f.lastWrite = f.now - f.intervalSeconds - kQuietWaitSeconds - 1.0;
            change(f);
        });
    };
    // a button held down: waited for, two minutes at most, and then only the copy
    CHECK(soon([](Facts& f) { f.held = true; }) == Action::Nothing);
    CHECK(soon([](Facts& f) { f.held = true; f.request = true; }) == Action::Nothing);
    CHECK(late([](Facts& f) { f.held = true; }) == Action::Recovery);
    CHECK(late([](Facts& f) { f.held = true; f.request = true; }) == Action::Recovery);
    // an edit left open: the files wait the same way, the copy does not wait
    CHECK(soon([](Facts& f) { f.editing = true; }) == Action::Nothing);
    CHECK(late([](Facts& f) { f.editing = true; }) == Action::Recovery);
    CHECK(soon([](Facts& f) { f.editing = true; f.request = true; }) == Action::Recovery);
    CHECK(with([](Facts& f) { f.request = true; }) == Action::Recovery);
    CHECK(with([](Facts& f) { f.example = true; }) == Action::Recovery);
    CHECK(with([](Facts& f) { f.writable = false; }) == Action::Recovery);
    CHECK(with([](Facts& f) { f.hasFile = false; }) == Action::Recovery);
    CHECK(with([](Facts& f) { f.changedOnDisk = true; }) == Action::Recovery);
}

TEST_CASE("replacing the project's files keeps what they were, and a cut-off replace puts both back", "[autosave]") {
    const Folder folder("replace");
    const fs::path project = folder.path / "p.json";
    const fs::path scene = folder.path / "p.scene.json";
    put(project, "project 1");
    put(scene, "scene 1");
    const std::vector<Write> writes{{scene, "scene 2"}, {project, "project 2"}};
    for (const Stop stop : {Stop::AfterTemporaries, Stop::AfterFirstRename}) {
        CHECK_FALSE(replace(folder.path, writes, Kind::Saved, stop).has_value());
        const auto back = finishInterrupted(folder.path);
        REQUIRE(back.has_value());
        CHECK(*back);
        CHECK(read(project) == "project 1");
        CHECK(read(scene) == "scene 1");
        CHECK_FALSE(*finishInterrupted(folder.path));
    }
    const auto kept = replace(folder.path, writes, Kind::Saved);
    REQUIRE(kept.has_value());
    CHECK(read(project) == "project 2");
    CHECK(read(scene) == "scene 2");
    CHECK(read(kept->folder / "p.json") == "project 1");
    CHECK(read(kept->folder / "p.scene.json") == "scene 1");
    REQUIRE(restore(folder.path, *kept).has_value());
    CHECK(read(project) == "project 1");
    CHECK(read(scene) == "scene 1");
}

TEST_CASE("putting an earlier version back is finished if it was cut off", "[autosave]") {
    const Folder folder("restorecut");
    const fs::path project = folder.path / "p.json";
    const fs::path scene = folder.path / "p.scene.json";
    put(project, "project 1");
    put(scene, "scene 1");
    const auto first = keepVersion(folder.path, Kind::Saved, {scene, project});
    REQUIRE(first.has_value());
    put(project, "project 2");
    put(scene, "scene 2");
    // A crash after the first of the two renames: the scene is the old one, the project is not yet.
    REQUIRE_FALSE(restore(folder.path, *first, Stop::AfterFirstRename).has_value());
    REQUIRE(finishInterrupted(folder.path).has_value());
    CHECK(read(project) == "project 1");
    CHECK(read(scene) == "scene 1");
}

TEST_CASE("nothing is overwritten when the version cannot be kept", "[autosave]") {
    const Folder folder("nokeep");
    const fs::path project = folder.path / "p.json";
    put(project, "mine");
    put(folder.path / ".avgen", "a file where the history folder would go");
    CHECK_FALSE(replace(folder.path, {{project, "other"}}, Kind::Saved).has_value());
    CHECK(read(project) == "mine");
}

TEST_CASE("pruning keeps the last own save and the newest autosaves, and only deletes its own folders", "[autosave]") {
    const Folder folder("prune");
    const fs::path project = folder.path / "p.json";
    put(project, std::string(100, 'x'));
    REQUIRE(keepVersion(folder.path, Kind::Saved, {project}).has_value());
    for (int i = 0; i < 8; ++i) {
        REQUIRE(keepVersion(folder.path, Kind::Autosave, {project}).has_value());
    }
    fs::create_directories(historyFolder(folder.path) / "mine");
    prune(folder.path);
    auto left = versions(folder.path);
    CHECK(left.size() == 6);
    CHECK(std::count_if(left.begin(), left.end(), [](const Version& v) { return v.kind == Kind::Saved; }) == 1);
    CHECK(fs::exists(historyFolder(folder.path) / "mine"));
    prune(folder.path, 150);
    left = versions(folder.path);
    REQUIRE(left.size() == 1);
    CHECK(left[0].kind == Kind::Saved);
}

TEST_CASE("a recovery copy is offered only when it is newer than the project", "[autosave]") {
    const Folder folder("recovery");
    const fs::path project = folder.path / "p.json";
    const fs::path copy = recoveryFile(project, true, folder.path / "prefs");
    CHECK(copy == folder.path / "p.recovery.json");
    CHECK(isRecoveryFile(copy));
    CHECK(recoveryFile(project, false, folder.path / "prefs").parent_path() == folder.path / "prefs");
    CHECK(recoveryFile({}, false, folder.path).filename() == "untitled.recovery.json");
    put(project, "saved");
    CHECK_FALSE(offerRecovery(copy, project));
    put(copy, "later");
    fs::last_write_time(copy, fs::last_write_time(project) + std::chrono::seconds(5));
    CHECK(offerRecovery(copy, project));
    fs::last_write_time(project, fs::last_write_time(copy) + std::chrono::seconds(5));
    CHECK_FALSE(offerRecovery(copy, project));
}

TEST_CASE("a process killed while it replaces the files leaves a matching pair", "[autosave]") {
    const Folder folder("kill");
    const fs::path project = folder.path / "p.json";
    const fs::path scene = folder.path / "p.scene.json";
    const std::string filler(4 * 1024 * 1024, '.');
    put(project, "0" + filler);
    put(scene, "0" + filler);
    for (int round = 0; round < 6; ++round) {
        const pid_t child = ::fork();
        REQUIRE(child >= 0);
        if (child == 0) {
            for (int n = 1;; ++n) {
                const std::string text = std::to_string(n % 10) + filler;
                (void)replace(folder.path, {{scene, text}, {project, text}}, Kind::Autosave);
                prune(folder.path);
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(120 + 37 * round));
        ::kill(child, SIGKILL);
        int status = 0;
        ::waitpid(child, &status, 0);
        REQUIRE(finishInterrupted(folder.path).has_value());
        CHECK(read(project).size() == filler.size() + 1);
        CHECK(read(project) == read(scene));
    }
}

TEST_CASE("a replace that had renamed every file is complete: the new files stay", "[autosave]") {
    const Folder folder("complete");
    const fs::path project = folder.path / "p.json";
    const fs::path scene = folder.path / "p.scene.json";
    put(project, "project 1");
    put(scene, "scene 1");
    CHECK_FALSE(replace(folder.path, {{scene, "scene 2"}, {project, "project 2"}}, Kind::Saved, Stop::AfterRenames).has_value());
    const auto back = finishInterrupted(folder.path);
    REQUIRE(back.has_value());
    CHECK_FALSE(*back);
    CHECK(read(project) == "project 2");
    CHECK(read(scene) == "scene 2");
}

TEST_CASE("rolling a cut-off replace back first keeps what was there", "[autosave]") {
    const Folder folder("rollback_keeps");
    const fs::path project = folder.path / "p.json";
    const fs::path scene = folder.path / "p.scene.json";
    put(project, "project 1");
    put(scene, "scene 1");
    CHECK_FALSE(replace(folder.path, {{scene, "scene 2"}, {project, "project 2"}}, Kind::Saved, Stop::AfterFirstRename).has_value());
    REQUIRE(finishInterrupted(folder.path).has_value());
    CHECK(read(scene) == "scene 1");
    bool kept = false;
    for (const Version& v : versions(folder.path)) {
        kept = kept || (v.kind == Kind::Autosave && read(v.folder / "p.scene.json") == "scene 2");
    }
    CHECK(kept);
}

TEST_CASE("a file outside the project's folder is never replaced", "[autosave]") {
    const Folder folder("outside");
    const Folder other("outside_other");
    const fs::path shared = other.path / "shared.scene.json";
    put(shared, "shared");
    REQUIRE(stage({{shared, "changed"}}).has_value());
    CHECK_FALSE(commit(folder.path, {shared}, Kind::Autosave).has_value());
    CHECK(read(shared) == "shared");
    CHECK_FALSE(fs::exists(temporaryFor(shared)));
}
