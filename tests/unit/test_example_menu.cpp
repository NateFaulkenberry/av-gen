// The bundled examples index (`--example`, and the tests' and tools' use of it): what it loads, and whether an entry can
// open on this machine.

#include "app/examples.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

using namespace avgen;

namespace {

std::set<std::string> namesWhere(const std::vector<app::ExampleInfo>& all, bool live, bool diagnostic) {
    std::set<std::string> out;
    for (const auto& e : all) {
        if (e.live == live && e.diagnostic == diagnostic) {
            out.insert(e.name);
        }
    }
    return out;
}

} // namespace

TEST_CASE("The index's 'live' must be a boolean", "[examples][live]") {
    const auto dir = std::filesystem::temp_directory_path() / "avgen-example-menu-test";
    std::filesystem::create_directories(dir);
    const auto index = dir / "index.json";
    std::ofstream(index) << R"({"examples":[{"name":"A","category":"C","description":"d","project":"a.json","live":"yes"}]})";
    CHECK_FALSE(app::loadExampleIndex(index).has_value());
    std::ofstream(index) << R"({"examples":[{"name":"A","category":"C","description":"d","project":"a.json","live":true},
                                            {"name":"B","category":"C","description":"d","project":"b.json"}]})";
    const auto ok = app::loadExampleIndex(index);
    REQUIRE(ok.has_value());
    REQUIRE(ok->size() == 2);
    CHECK((*ok)[0].live);
    CHECK_FALSE((*ok)[1].live);
    std::filesystem::remove_all(dir);
}

TEST_CASE("The index's 'diagnostic' must be a boolean", "[examples][live][adr1720]") {
    const auto dir = std::filesystem::temp_directory_path() / "avgen_example_diagnostic_test";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    std::ofstream(dir / "index.json") << R"({"examples":[
        {"name":"Lab","category":"Diagnostics","description":"d","project":"b.json","live":true,"diagnostic":true}]})";
    const auto all = app::loadExampleIndex(dir / "index.json");
    REQUIRE(all.has_value());
    CHECK((*all)[0].diagnostic);
    std::ofstream(dir / "index.json") << R"({"examples":[
        {"name":"Lab","category":"Diagnostics","description":"d","project":"b.json","live":true,"diagnostic":"yes"}]})";
    CHECK_FALSE(app::loadExampleIndex(dir / "index.json").has_value());
    std::filesystem::remove_all(dir);
}

TEST_CASE("The real index: its live entries and its diagnostic one", "[examples][live]") {
#ifndef AVGEN_SOURCE_DIR
    SKIP("AVGEN_SOURCE_DIR not defined");
#else
    const auto all = app::loadExampleIndex(std::filesystem::path(AVGEN_SOURCE_DIR) / "examples" / "index.json");
    REQUIRE(all.has_value());
    const auto live = namesWhere(*all, true, false);
    for (const char* name : {"Astral Forge Live", "Digital Mosh Live", "Sonic Live", "Sonic Abstract - Glitch Signal",
                             "Sonic VFX - Event Horizon", "Rainbow World"}) {
        INFO(name);
        CHECK(live.contains(name));
    }
    CHECK(namesWhere(*all, true, true).contains("Audio Response Lab"));
#endif
}

// An entry whose files are missing says which.
TEST_CASE("An example whose files are missing says so, and how to make them", "[examples]") {
    const auto dir = std::filesystem::temp_directory_path() / "avgen_example_status_test";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    // A project that names a scene and a song, neither of which exists yet.
    std::ofstream(dir / "p.json") << R"({"format":"avgen-project","assets":{
        "scene":{"kind":"composition","path":{"path":"p.scene.json"}},"audio":{"path":"song.wav"}}})";
    std::ofstream(dir / "index.json") << R"({"examples":[
        {"name":"Gen","category":"C","description":"d","project":"p.json","generate":"python3 make.py"},
        {"name":"Gone","category":"C","description":"d","project":"absent.json"}]})";
    const auto all = app::loadExampleIndex(dir / "index.json");
    REQUIRE(all.has_value());
    REQUIRE(all->size() == 2);
    const app::ExampleInfo& gen = (*all)[0];
    CHECK(gen.generate == "python3 make.py");
    REQUIRE(gen.required.size() == 1);
    CHECK(gen.required[0] == (dir / "p.scene.json").lexically_normal());
    CHECK(gen.audio == (dir / "song.wav").lexically_normal());

    // The scene is missing: it cannot open.
    auto status = app::exampleStatus(gen);
    CHECK(status.readiness == app::ExampleReadiness::Unavailable);
    REQUIRE(status.missing.size() == 2); // the required file first, then the song
    CHECK(status.missing[0] == gen.required[0]);
    CHECK(status.missing[1] == gen.audio);

    // The generator has run: the scene opens, but without its song.
    std::ofstream(dir / "p.scene.json") << "{}";
    status = app::exampleStatus(gen);
    CHECK(status.readiness == app::ExampleReadiness::NoAudio);

    std::ofstream(dir / "song.wav") << "x";
    status = app::exampleStatus(gen);
    CHECK(status.readiness == app::ExampleReadiness::Ready);
    CHECK(status.missing.empty());
    CHECK(app::exampleStatus((*all)[1]).readiness == app::ExampleReadiness::Unavailable);

    // `generate` is a command or nothing.
    std::ofstream(dir / "index.json") << R"({"examples":[{"name":"A","category":"C","description":"d","project":"p.json","generate":1}]})";
    CHECK_FALSE(app::loadExampleIndex(dir / "index.json").has_value());
    std::filesystem::remove_all(dir);
}

// "~/..." in a project is the user's home, exactly as the project loader reads it (app/project_paths.hpp).
TEST_CASE("An example's song under ~ is looked for in the home folder", "[examples]") {
    const char* home = std::getenv("HOME");
    if (home == nullptr || *home == '\0') {
        SKIP("no HOME");
    }
    const auto dir = std::filesystem::temp_directory_path() / "avgen_example_home_test";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    std::ofstream(dir / "p.json") << R"({"format":"avgen-project","assets":{"audio":{"path":"~/x/song.wav"}}})";
    std::ofstream(dir / "index.json") << R"({"examples":[{"name":"A","category":"C","description":"d","project":"p.json"}]})";
    const auto all = app::loadExampleIndex(dir / "index.json");
    REQUIRE(all.has_value());
    CHECK((*all)[0].audio == (std::filesystem::path(home) / "x" / "song.wav").lexically_normal());
    std::filesystem::remove_all(dir);
}

// ADR-1343: a hidden entry stays in the index (and in every index test, which still loads it).
TEST_CASE("A hidden example is in the index, marked", "[examples][live][adr1343]") {
    const auto dir = std::filesystem::temp_directory_path() / "avgen_example_hidden_test";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    std::ofstream(dir / "index.json") << R"({"examples":[{"name":"A","category":"C","description":"d","project":"a.json","hidden":"yes"}]})";
    CHECK_FALSE(app::loadExampleIndex(dir / "index.json").has_value());
    std::ofstream(dir / "index.json") << R"({"examples":[{"name":"A","category":"C","description":"d","project":"a.json","hidden":true}]})";
    const auto ok = app::loadExampleIndex(dir / "index.json");
    REQUIRE(ok.has_value());
    CHECK((*ok)[0].hidden);
    std::filesystem::remove_all(dir);
}

// The owner's cut (2026-10-14): the Sonic VFX family offered exactly six; the other ten are hidden, not deleted.
// Aurora Borealis joined it on 2026-10-24 (the owner: "put the aurora scene under Sonic VFX"); its Feline Footwear
// version is the eleventh hidden one (pass 3: Sabertooth is the offered song).
TEST_CASE("The real index offers seven Sonic VFX scenes", "[examples][live][adr1343]") {
#ifndef AVGEN_SOURCE_DIR
    SKIP("AVGEN_SOURCE_DIR not defined");
#else
    const auto all = app::loadExampleIndex(std::filesystem::path(AVGEN_SOURCE_DIR) / "examples" / "index.json");
    REQUIRE(all.has_value());
    std::set<std::string> offered;
    std::size_t hiddenVfx = 0;
    for (const auto& e : *all) {
        if (e.category != "Sonic VFX") {
            continue;
        }
        if (e.hidden) {
            ++hiddenVfx;
        } else {
            offered.insert(e.name);
        }
    }
    CHECK(offered == std::set<std::string>{"Sonic VFX - Cymatic Plate", "Sonic VFX - Feedback Mirror",
                                           "Sonic VFX - Datascape", "Sonic VFX - Ember Forest",
                                           "Sonic VFX - The Corrupted Cathedral", "Sonic VFX - Event Horizon",
                                           "Sonic VFX - Aurora Borealis"});
    CHECK(hiddenVfx == 10); // the Aurora Borealis Feline Footwear version is gone (2026-10-26)
#endif
}
