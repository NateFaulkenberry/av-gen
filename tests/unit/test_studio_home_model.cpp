// ADR-2275: Home's data -- Recent (missing kept), Continue, the examples catalogue and Start here.

#include "ui/studio/home_model.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

using namespace avgen;
using namespace avgen::ui::studio;
using Catch::Matchers::ContainsSubstring;
namespace fs = std::filesystem;

namespace {

constexpr std::int64_t kNow = 1764250000;

struct Scratch {
    fs::path root = fs::temp_directory_path() / "avgen_home_model_test";
    Scratch() {
        fs::remove_all(root);
        fs::create_directories(root);
    }
    ~Scratch() { fs::remove_all(root); }
    Scratch(const Scratch&) = delete;
    Scratch& operator=(const Scratch&) = delete;
    fs::path touch(const fs::path& rel) const {
        const fs::path p = root / rel;
        fs::create_directories(p.parent_path());
        std::ofstream(p) << "{}\n";
        return p;
    }
};

HomeOptions options(std::set<fs::path> missing = {}) {
    HomeOptions o;
    o.now = kNow;
    o.home = "/home/someone";
    o.presence = [missing = std::move(missing)](const app::RecentEntry& e) {
        return missing.contains(e.path) ? app::RecentPresence::Missing : app::RecentPresence::Present;
    };
    return o;
}

} // namespace

TEST_CASE("Home: last-opened text and locations", "[studio][home]") {
    CHECK(lastOpenedText(std::nullopt, kNow).empty());
    CHECK(lastOpenedText(kNow + 10, kNow).empty());
    CHECK(lastOpenedText(kNow - 5, kNow) == "just now");
    CHECK(lastOpenedText(kNow - 60, kNow) == "1 minute ago");
    CHECK(lastOpenedText(kNow - 7200, kNow) == "2 hours ago");
    CHECK(lastOpenedText(kNow - 90000, kNow) == "yesterday");
    CHECK(lastOpenedText(kNow - 3 * 86400, kNow) == "3 days ago");
    CHECK(lastOpenedText(kNow - 30 * 86400, kNow).size() == 10); // a date, YYYY-MM-DD
    CHECK(displayLocation("/home/someone/Documents/AV Gen", "/home/someone") == "~/Documents/AV Gen");
    CHECK(displayLocation("/home/someone", "/home/someone") == "~");
    CHECK(displayLocation("/Volumes/Work", "/home/someone") == "/Volumes/Work");
    CHECK(displayLocation("/home/someoneelse/x", "/home/someone") == "/home/someoneelse/x");
}

TEST_CASE("Home: Recent keeps missing entries, marked, and Continue skips them", "[studio][home]") {
    const std::vector<app::RecentEntry> recent = {
        {"/Volumes/Drive/Feline/Feline.json", kNow - 60},
        {"/home/someone/Documents/AV Gen/Tide Garden/Tide Garden.json", kNow - 90000},
        {"/home/someone/Desktop/Neon/Neon.json", std::nullopt},
    };
    const HomeModel m = buildHome(recent, {}, options({"/Volumes/Drive/Feline/Feline.json"}));
    REQUIRE(m.recent.size() == 3);
    CHECK(m.recent[0].missing);
    CHECK_THAT(m.recent[0].missingText, ContainsSubstring("Not found"));
    CHECK(m.recent[0].location == "/Volumes/Drive/Feline");
    CHECK_FALSE(m.recent[1].missing);
    CHECK(m.recent[1].name == "Tide Garden");
    CHECK(m.recent[1].location == "~/Documents/AV Gen/Tide Garden");
    CHECK(m.recent[1].lastOpened == "yesterday");
    CHECK(m.recent[2].lastOpened.empty()); // carried from a version 1 list
    REQUIRE(m.continueCard.has_value());
    CHECK(m.continueCard->name == "Tide Garden");
    CHECK(m.continueCard->lastOpened == "yesterday");
    CHECK_FALSE(m.firstRun);
}

TEST_CASE("Home: two projects with one name are told apart by their folders", "[studio][home]") {
    const std::vector<app::RecentEntry> recent = {
        {"/a/main/show/night.json", kNow},
        {"/a/worktree/show/night.json", kNow},
        {"/a/other/day.json", kNow},
    };
    const HomeModel m = buildHome(recent, {}, options());
    CHECK(m.recent[0].name == "night (main/show)");
    CHECK(m.recent[1].name == "night (worktree/show)");
    CHECK(m.recent[2].name == "day");
}

TEST_CASE("Home: a first run explains what a project is and that the person chooses where it goes", "[studio][home]") {
    const HomeModel m = buildHome({}, {}, options());
    CHECK(m.firstRun);
    CHECK_FALSE(m.continueCard.has_value());
    CHECK_THAT(m.firstRunText, ContainsSubstring("You choose where each one lives"));
    CHECK(m.firstRunText.find("Documents") == std::string::npos); // ADR-2660: no default projects folder
    REQUIRE(m.startHere.size() == 3);
    CHECK(m.startHere[0].id == "describe");

    HomeOptions manual = options();
    manual.manualOnly = true;
    const HomeModel n = buildHome({}, {}, manual);
    REQUIRE(n.startHere.size() == 2);
    CHECK(n.startHere[0].id == "example"); // no "Describe a world" with agents off
}

TEST_CASE("Home: the examples catalogue, by family, filtered, with readiness", "[studio][home]") {
    Scratch scratch;
    const fs::path ready = scratch.touch("ready/ready.json");
    const fs::path silent = scratch.touch("silent/silent.json");

    std::vector<app::ExampleInfo> examples(5);
    examples[0].name = "Ready Live";
    examples[0].category = "Sonic VFX";
    examples[0].file = ready;
    examples[0].live = true;
    examples[0].required = {ready};
    examples[1].name = "Silent Film";
    examples[1].category = "Showcase";
    examples[1].file = silent;
    examples[1].required = {silent};
    examples[1].audio = scratch.root / "song-not-here.wav";
    examples[2].name = "Generated";
    examples[2].category = "Showcase";
    examples[2].file = scratch.root / "gen" / "gen.json";
    examples[2].required = {examples[2].file};
    examples[2].generate = "python3 tools/make_gen.py";
    examples[3].name = "Cut";
    examples[3].category = "Showcase";
    examples[3].file = ready;
    examples[3].hidden = true;
    examples[4].name = "Another Live";
    examples[4].category = "Sonic VFX";
    examples[4].file = ready;
    examples[4].live = true;

    HomeOptions o = options();
    HomeModel m = buildHome({}, examples, o);
    CHECK(m.exampleCount == 4); // the hidden one is not offered
    REQUIRE(m.examples.size() == 2);
    CHECK(m.examples[0].category == "Sonic VFX"); // first appearance in the index
    CHECK(m.examples[0].cards.size() == 2);
    REQUIRE(m.examples[1].cards.size() == 2);

    const ExampleCard& readyCard = m.examples[0].cards[0];
    CHECK(readyCard.canStart);
    CHECK(readyCard.canOpen);
    CHECK(readyCard.status.empty());
    CHECK(readyCard.index == 0);

    const ExampleCard& silentCard = m.examples[1].cards[0];
    CHECK(silentCard.readiness == app::ExampleReadiness::NoAudio);
    CHECK(silentCard.status == "No audio");
    CHECK(silentCard.canStart);

    const ExampleCard& genCard = m.examples[1].cards[1];
    CHECK(genCard.readiness == app::ExampleReadiness::Unavailable);
    CHECK(genCard.status == "Not installed");
    CHECK_FALSE(genCard.canStart);
    CHECK_FALSE(genCard.canOpen);
    CHECK(genCard.unavailableReason == "Not installed: this example's files aren't in this copy of AV Gen.");
    CHECK_THAT(genCard.tooltip, ContainsSubstring("Not installed: this example's files aren't in this copy of AV Gen."));
    CHECK_THAT(genCard.tooltip, !ContainsSubstring("python3 tools/make_gen.py"));
    CHECK_THAT(genCard.unavailableReason, !ContainsSubstring("python3 tools/make_gen.py"));

    o.filter = ExampleFilter::Live;
    m = buildHome({}, examples, o);
    CHECK(m.exampleCount == 2);
    REQUIRE(m.examples.size() == 1);
    CHECK(m.examples[0].category == "Sonic VFX");

    o.filter = ExampleFilter::Offline;
    m = buildHome({}, examples, o);
    CHECK(m.exampleCount == 2);
    REQUIRE(m.examples.size() == 1);
    CHECK(m.examples[0].category == "Showcase");
}

TEST_CASE("Home: the repository's own examples index builds a catalogue", "[studio][home]") {
    auto examples = app::loadExampleIndex(fs::path(AVGEN_SOURCE_DIR) / "examples" / "index.json");
    REQUIRE(examples.has_value());
    const HomeModel all = buildHome({}, *examples, options());
    HomeOptions live = options();
    live.filter = ExampleFilter::Live;
    HomeOptions offline = options();
    offline.filter = ExampleFilter::Offline;
    const std::size_t hidden = static_cast<std::size_t>(
        std::count_if(examples->begin(), examples->end(), [](const app::ExampleInfo& e) { return e.hidden; }));
    CHECK(all.exampleCount == examples->size() - hidden);
    CHECK(buildHome({}, *examples, live).exampleCount + buildHome({}, *examples, offline).exampleCount ==
          all.exampleCount);
    for (const ExampleGroup& g : all.examples) {
        CHECK_FALSE(g.cards.empty());
    }
}
