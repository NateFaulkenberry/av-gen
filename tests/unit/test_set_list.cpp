// ADR-2425 (Studio UI overhaul, Phase F, piece F-6): the set list.
//
//   * the list is the performer's own projects (fixture projects in a temporary folder here), in their order, kept in
//     the machine's settings;
//   * cue sources: the person's (a button, Page Up and Down, a MIDI program change, a mapped step) may cue; an agent and
//     another session may not, and the live policy holds `project.open` for them during a show;
//   * cold or warm: an entry this machine has not loaded since the project or the executable changed is cold;
//   * the MIDI cue demo: a program change injected on a virtual source reaches the set list as a cue, through the engine.

#include "ai/tool_api.hpp"
#include "api/describe.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "app/live_scenes.hpp"
#include "app/set_list.hpp"
#include "app/settings.hpp"
#include "core/time.hpp"
#include "support/temp_dir.hpp"
#include "ui/studio/set_list_view.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <filesystem>
#include <fstream>

using namespace avgen;
namespace fs = std::filesystem;
using nlohmann::json;

namespace {

// A fixture project file in its own folder, the way a project lives on disk (Name/Name.json).
fs::path fixture(const fs::path& root, const std::string& name) {
    const fs::path dir = root / name;
    fs::create_directories(dir);
    const fs::path file = dir / (name + ".json");
    std::ofstream(file) << R"({"format":"avgen-project"})";
    return file;
}

} // namespace

TEST_CASE("The set list keeps the performer's own projects in their order", "[setlist][adr2425]") {
    const fs::path root = testsupport::processTempDir() / "setlist-order";
    fs::remove_all(root);
    const fs::path a = fixture(root, "Alpha");
    const fs::path b = fixture(root, "Beta");
    const fs::path c = fixture(root, "Gamma");

    app::SetList list;
    CHECK(list.add(a));
    CHECK(list.add(b));
    CHECK(list.add(c));
    CHECK_FALSE(list.add(b));                      // already listed
    CHECK_FALSE(list.add(root / "Beta" / ".." / "Beta" / "Beta.json")); // the same file by another spelling
    CHECK_FALSE(list.add({}));
    REQUIRE(list.size() == 3);
    CHECK(list.entries()[1].name == "Beta");
    CHECK(list.indexOf(c) == 2);
    CHECK(list.indexOf(root / "Nope" / "Nope.json") == -1);

    CHECK(list.move(2, -1) == 1);
    CHECK(list.entries()[1].name == "Gamma");
    CHECK(list.move(0, -5) == 0); // clamped at the top
    CHECK(list.move(0, 9) == 2);  // and at the bottom
    CHECK(list.entries()[2].name == "Alpha");
    CHECK(list.move(7, 1) == -1);
    CHECK(list.remove(0));
    CHECK_FALSE(list.remove(5));
    REQUIRE(list.size() == 2);

    // Kept in the machine's settings and read back whole.
    app::AppSettings settings;
    settings.live.setList = list.toPaths();
    const auto loaded = app::AppSettings::fromJson(settings.toJson());
    REQUIRE(loaded.has_value());
    const app::SetList back = app::SetList::fromPaths(loaded->live.setList);
    REQUIRE(back.size() == 2);
    CHECK(back.entries()[0].file == list.entries()[0].file);
    CHECK(back.entries()[1].name == list.entries()[1].name);
    fs::remove_all(root);
}

TEST_CASE("The warm ledger is part of the settings", "[setlist][settings][adr2425]") {
    app::AppSettings settings;
    settings.live.warmed.push_back({"/some/Project.json", 42, 7});
    const auto loaded = app::AppSettings::fromJson(settings.toJson());
    REQUIRE(loaded.has_value());
    REQUIRE(loaded->live.warmed.size() == 1);
    CHECK(loaded->live.warmed[0].file == "/some/Project.json");
    CHECK(loaded->live.warmed[0].project == 42);
    CHECK(loaded->live.warmed[0].exe == 7);
    // A machine with no set list writes none.
    CHECK_FALSE(app::AppSettings{}.toJson().at("live").contains("setList"));
}

TEST_CASE("An entry is cold until this machine has loaded it, and again when the project or the app changes",
          "[setlist][adr2425]") {
    const fs::path root = testsupport::processTempDir() / "setlist-warm";
    fs::remove_all(root);
    const fs::path file = fixture(root, "Warmth");
    app::SetList list;
    REQUIRE(list.add(file));
    const app::SetListEntry& entry = list.entries()[0];
    app::WarmLedger ledger;
    constexpr std::int64_t exe = 1000;

    CHECK(app::entryStatus(entry, ledger, exe).health == app::EntryHealth::Cold);
    CHECK(app::entryStatus(entry, ledger, exe).text == app::kColdWarning);

    ledger.record(file, app::fileStamp(file), exe);
    CHECK(app::entryStatus(entry, ledger, exe).health == app::EntryHealth::Ready);
    CHECK(app::entryStatus(entry, ledger, exe).text.empty());
    CHECK(app::entryStatus(entry, ledger, exe + 1).health == app::EntryHealth::Cold); // the app was rebuilt

    fs::last_write_time(file, fs::last_write_time(file) + std::chrono::hours(1)); // the project was edited
    CHECK(app::entryStatus(entry, ledger, exe).health == app::EntryHealth::Cold);

    fs::remove_all(root);
    const app::EntryStatus gone = app::entryStatus(entry, ledger, exe);
    CHECK(gone.health == app::EntryHealth::Missing);
    CHECK(gone.text == app::kMissingText);
}

TEST_CASE("The set list's rows say which entry plays, which is cold and which cannot be cued", "[setlist][ui][adr2425]") {
    const fs::path root = testsupport::processTempDir() / "setlist-rows";
    fs::remove_all(root);
    const fs::path a = fixture(root, "One");
    const fs::path b = fixture(root, "Two");
    const fs::path c = fixture(root, "Three");
    app::SetList list;
    list.add(a);
    list.add(b);
    list.add(c);
    fs::remove_all(root / "Three");
    app::WarmLedger ledger;
    ledger.record(a, app::fileStamp(a), 5);

    ui::studio::SetListView view = ui::studio::buildSetListView(list, ledger, 5, a);
    REQUIRE(view.rows.size() == 3);
    CHECK(view.rows[0].current);
    CHECK_FALSE(view.rows[0].canCue); // already playing
    CHECK(view.rows[0].status.empty());
    CHECK(view.rows[1].status == app::kColdWarning);
    CHECK(view.rows[1].canCue);
    CHECK(view.rows[1].tone == ui::studio::Tone::Warn);
    CHECK(view.rows[2].status == app::kMissingText);
    CHECK_FALSE(view.rows[2].canCue);
    CHECK(view.canPrev);
    CHECK(view.canNext);

    view = ui::studio::buildSetListView(app::SetList{}, ledger, 5, a);
    CHECK(view.rows.empty());
    CHECK(view.empty == ui::studio::kSetListEmpty);
    CHECK_FALSE(view.canNext);
    fs::remove_all(root);
}

TEST_CASE("Only the person cues: an agent and another session are refused", "[setlist][api][adr2425]") {
    for (const app::CueSource source : {app::CueSource::Button, app::CueSource::Key, app::CueSource::Midi,
                                        app::CueSource::Mapped}) {
        INFO(app::cueSourceName(source));
        CHECK(app::cueRefusal(source).empty());
    }
    for (const app::CueSource source : {app::CueSource::Agent, app::CueSource::External}) {
        INFO(app::cueSourceName(source));
        const std::string why = app::cueRefusal(source);
        CHECK_FALSE(why.empty());
        CHECK(why.find("never") != std::string::npos);
    }
}

TEST_CASE("A live host refuses project.open to the assistant and to another session, so a cue has no second door",
          "[setlist][api][session][live][adr2425]") {
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadFile(fs::path(AVGEN_SOURCE_DIR) / "examples" / "helix" / "helix.scene.json").has_value());
    api::LocalHost host(engine);
    host.setShowPredicate([] { return true; }, [] { return std::optional<double>(1.0); });
    const auto session = [&host](api::ClientKind kind) {
        api::SessionOptions o;
        o.client = api::ClientInfo{kind, "k", "1"};
        o.policy = api::HostPolicy::Live;
        auto s = api::Session::create(std::move(o), host);
        REQUIRE(s.has_value());
        (*s)->pump();
        return std::move(*s);
    };
    for (const api::ClientKind kind : {api::ClientKind::StudioAgent, api::ClientKind::Mcp}) {
        auto other = session(kind);
        const api::CallResult r = other->call("project.open", json{{"path", "/nowhere/Nothing.json"}});
        REQUIRE_FALSE(r.success);
        CHECK(r.error->code == ai::ToolErrorCode::Busy);
        CHECK(r.error->details.at("liveShow") == "never");
        CHECK_FALSE(other->availability("project.open").available);
    }
    // And no tool in the catalogue is a cue: nothing is named for the set list.
    const ai::ToolRegistry registry = api::makeCatalogueRegistry();
    for (const ai::Tool* tool : registry.all()) {
        INFO(tool->definition.name);
        CHECK(tool->definition.name.find("set_list") == std::string::npos);
        CHECK(tool->definition.name.find("cue") == std::string::npos);
    }
}

TEST_CASE("Page Up, Page Down and a mapped step walk the list; a program change picks an entry", "[setlist][adr2425]") {
    // Page Down from the second of three is the third; Page Up from the first wraps to the last.
    auto request = app::keyCue(+1, 1, 3, false);
    REQUIRE(request.has_value());
    CHECK(request->source == app::CueSource::Key);
    CHECK(request->index == 2);
    CHECK(app::keyCue(-1, 0, 3, false)->index == 2);
    // From a project that is not listed, the keys do nothing unless live input runs (as Page Up always did).
    CHECK_FALSE(app::keyCue(+1, -1, 3, false).has_value());
    CHECK(app::keyCue(+1, -1, 3, true)->index == 0);
    CHECK_FALSE(app::keyCue(+1, 0, 0, true).has_value()); // no list, no cue

    // A program change is entry (program mod count) and wins over a mapped step that arrived with it.
    auto program = app::controlCue(7, 1, 0, 5, false);
    REQUIRE(program.has_value());
    CHECK(program->source == app::CueSource::Midi);
    CHECK(program->index == 2);
    auto mapped = app::controlCue(std::nullopt, -1, 0, 3, false);
    REQUIRE(mapped.has_value());
    CHECK(mapped->source == app::CueSource::Mapped);
    CHECK(mapped->index == 2);
    CHECK_FALSE(app::controlCue(std::nullopt, 0, 0, 3, true).has_value());
    CHECK_FALSE(app::controlCue(3, 0, 0, 0, true).has_value());
}

TEST_CASE("MIDI cue demo: a program change on a virtual source cues the set list through the engine",
          "[setlist][midi][adr2425]") {
    app::Engine engine(app::EngineMode::Live);
    engine.setLiveControl(false); // no device: the injected bytes are the controller
    REQUIRE(engine.setLiveSonic(true).has_value());
    FixedStepClock clock(60.0);
    engine.update(engine.tick(clock));

    const fs::path root = testsupport::processTempDir() / "setlist-midi";
    fs::remove_all(root);
    app::SetList list;
    for (const char* name : {"Opener", "Middle", "Closer"}) {
        list.add(fixture(root, name));
    }
    const auto taken = [&] {
        return app::controlCue(engine.control().takeProgramChange(), engine.control().takeLiveSceneSteps(), 0,
                               static_cast<int>(list.size()), engine.liveSonic());
    };

    CHECK_FALSE(taken().has_value()); // nothing asked, nothing cued

    engine.control().injectMidi(std::array<std::uint8_t, 2>{0xC0, 2}, "virtual controller"); // program 2
    engine.update(engine.tick(clock));
    auto cue = taken();
    REQUIRE(cue.has_value());
    CHECK(cue->source == app::CueSource::Midi);
    CHECK(app::cueRefusal(cue->source).empty());
    REQUIRE(cue->index >= 0);
    CHECK(list.entries()[static_cast<std::size_t>(cue->index)].name == "Closer");
    CHECK_FALSE(taken().has_value()); // taken once

    engine.control().injectMidi(std::array<std::uint8_t, 2>{0xC0, 4}, "virtual controller"); // 4 mod 3 = entry 1
    engine.update(engine.tick(clock));
    cue = taken();
    REQUIRE(cue.has_value());
    CHECK(list.entries()[static_cast<std::size_t>(cue->index)].name == "Middle");
    fs::remove_all(root);
}

TEST_CASE("The rung each project last settled at is part of this machine's settings", "[settings][live-quality][adr3062]") {
    app::AppSettings settings;
    settings.live.lastRung["/some/Heavy.json"] = 3;
    settings.live.lastRung["/some/Light.json"] = 0;
    const auto json = settings.toJson();
    CHECK(json.at("live").at("lastRung").at("/some/Heavy.json") == "low"); // the level's token, readable in the file
    const auto loaded = app::AppSettings::fromJson(json);
    REQUIRE(loaded.has_value());
    CHECK(loaded->live.lastRung == settings.live.lastRung);
    CHECK_FALSE(app::AppSettings{}.toJson().at("live").contains("lastRung"));
}

TEST_CASE("A renamed project keeps its place in the set list", "[setlist][moved][follow]") {
    const fs::path root = testsupport::processTempDir() / "setlist-renamed";
    fs::remove_all(root);
    const fs::path a = fixture(root, "Alpha");
    const fs::path b = fixture(root, "Beta");
    app::SetList list;
    REQUIRE(list.add(a));
    REQUIRE(list.add(b));
    fs::rename(root / "Alpha", root / "Omega");
    const fs::path now = root / "Omega" / "Alpha.json";
    CHECK(list.relocate(a, now));
    REQUIRE(list.size() == 2);
    CHECK(list.indexOf(now) == 0);
    CHECK(list.indexOf(a) < 0);
    CHECK_FALSE(list.relocate(a, now)); // no longer listed under that name
}
