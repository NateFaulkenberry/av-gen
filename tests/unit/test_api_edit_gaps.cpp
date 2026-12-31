// ADR-2429..2432: the engine gaps the Studio Edit tabs ran into.
//
//   2429  modulation.set_route (a route's chain, op, polarity, component, source, target as one edit) and an atomic
//         modulation.create (a route that does not bind is not left behind);
//   2430  a shot or a marker is edited, moved and removed through document.patch on the project's `sequence` block (no
//         dedicated tool), one undo entry each, refused during a show;
//   2431  audio.import_stem, audio.remove_stem and asset.import_audio are undoable: recorded by the implicit
//         transaction, one history entry, undo and redo restoring the project's entries (the files stay);
//   2432  audio.get_feeds, and the key times of sequencer.get_state.

#include "ai/engine_tools.hpp"
#include "ai/tool_api.hpp"
#include "ai/tool_context.hpp"
#include "ai/transaction.hpp"
#include "api/describe.hpp"
#include "api/session.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/edit_capture.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "audio/audio_file.hpp"
#include "support/synth.hpp"
#include "ui/edit_history.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <set>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("avgen_editgaps_" + name + "_" + std::to_string(getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    return fs::weakly_canonical(dir);
}

std::string code(const api::CallResult& r) {
    if (r.error) {
        UNSCOPED_INFO(r.error->message);
    }
    return r.error ? ai::toolErrorCodeName(r.error->code) : "none";
}

std::string code(const ai::ToolResult& r) {
    if (r.error) {
        UNSCOPED_INFO(r.error->message);
    }
    return r.error ? ai::toolErrorCodeName(r.error->code) : "none";
}

fs::path writeWav(const fs::path& path, float seconds = 1.0f, float hz = 60.0f) {
    constexpr std::uint32_t rate = 48000;
    const auto frames = static_cast<std::size_t>(seconds * rate);
    auto mono = testsupport::mix(testsupport::clickTrack(120.0f, rate, frames), testsupport::sine(hz, rate, frames, 0.4f));
    auto file = audio::AudioFile::fromInterleaved(testsupport::interleave(mono, 2), 2, rate);
    REQUIRE(file.writeWav(path).has_value());
    return path;
}

void addParams(app::Engine& engine) {
    engine.params().add(
        params::ParamDesc<float>{.path = "test/gain", .defaultValue = 1.0f, .hardMin = 0.0f, .hardMax = 10.0f});
    engine.params().add(
        params::ParamDesc<float>{.path = "test/other", .defaultValue = 1.0f, .hardMin = 0.0f, .hardMax = 10.0f});
    // A crowd simulation parameter: a route that integrates is refused by the bind (ADR-2225), after the tool's own
    // checks, so it is the case where only binding can say no.
    engine.params().add(
        params::ParamDesc<float>{.path = "crowds/g/density", .defaultValue = 1.0f, .hardMin = 0.0f, .hardMax = 10.0f});
}

// A session over a real engine with a project, the Studio history sink installed: a call is one history entry.
struct Rig {
    fs::path root;
    fs::path read;
    fs::path write;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    app::EditSystem edits;
    std::unique_ptr<api::Session> s;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;

    explicit Rig(const std::string& name, api::HostPolicy policy = api::HostPolicy::Authoring)
        : root(freshDir(name)), read(root / "exports"), write(root / "work") {
        fs::create_directories(read);
        fs::create_directories(write);
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        o.permissions.readRoots = {read};
        o.permissions.writeRoots = {write};
        o.policy = policy;
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
        ok("project.create", json{{"path", "gaps/"}, {"scene", "empty"}});
        addParams(engine);
        edits.attach(&engine);
        sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, s->transactionSink());
        REQUIRE(s->setTransactionSink(sink.get()).has_value());
    }
    ~Rig() {
        if (s) {
            (void)s->setTransactionSink(nullptr);
        }
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;

    api::CallResult call(const std::string& tool, const json& args, const api::CallOptions& o = {}) {
        return s->call(tool, args, o);
    }
    api::CallResult ok(const std::string& tool, const json& args, const api::CallOptions& o = {}) {
        auto r = call(tool, args, o);
        INFO(tool << ": " << code(r) << "\n" << args.dump().substr(0, 2000));
        REQUIRE(r.success);
        return r;
    }
    [[nodiscard]] fs::path stems() const {
        return fs::weakly_canonical(write / "gaps" / "audio");
    }
    [[nodiscard]] std::size_t undoSize() const { return edits.history().undoSize(); }
    bool undo() { return edits.execute(app::EditAction::Undo, engine); }
    bool redo() { return edits.execute(app::EditAction::Redo, engine); }
};

// A bare registry over an engine: no session, so no rollback hides what the tool itself left behind.
struct Bare {
    app::Engine engine{app::EngineMode::Offline};
    ai::ToolRegistry registry;
    ai::ToolContext ctx{engine};
    Bare() {
        ai::registerEngineTools(registry);
        engine.newComposition();
        addParams(engine);
        markBase();
    }
    ai::ToolResult call(const std::string& name, json args = json::object()) { return registry.invoke(name, args, ctx); }
    // A new composition carries routes of its own; the ones a test makes come after them.
    [[nodiscard]] std::size_t baseRoutes() const { return base_; }
    [[nodiscard]] params::ModRoute& mine() { return engine.modulator().routes().at(base_); }
    std::size_t base_ = 0;
    void markBase() { base_ = engine.modulator().routes().size(); }
};

json op(const std::string& o, const std::string& path, json value = nullptr) {
    json j{{"op", o}, {"path", path}};
    if (!value.is_null()) {
        j["value"] = std::move(value);
    }
    return j;
}

} // namespace

// ---- ADR-2429: modulation.set_route ---------------------------------------------------------------------------------

TEST_CASE("ADR-2429: modulation.set_route changes a route's chain, op, polarity and target in place",
          "[api][modulation][adr2429]") {
    Bare b;
    REQUIRE(b.call("modulation.create", json{{"source", "audio.bass"}, {"target", "test/gain"}, {"amount", 0.5}}).success);
    const json chain{{"delayMs", 120.0}, {"gain", 3.0}, {"threshold", "subtract"}, {"thresholdLevel", 0.4}};
    const auto r = b.call("modulation.set_route", json{{"index", b.baseRoutes()}, {"chain", chain}, {"op", "multiply"}, {"polarity", "bipolar"}});
    INFO((r.error ? r.error->message : std::string{}));
    REQUIRE(r.success);
    const auto& route = b.mine();
    CHECK(route.chain.delayMs == 120.0f);
    CHECK(route.chain.gain == 3.0f);
    CHECK(route.op == params::ModOp::Multiply);
    CHECK(route.polarity == params::Polarity::Bipolar);
    CHECK(route.amount == 0.5f); // depth is set_depth's
    CHECK(r.value.at("bound") == true);
    CHECK(r.value.at("chain").at("delayMs").get<double>() == 120.0);
    CHECK(b.engine.modulator().routes().size() == b.baseRoutes() + 1);

    SECTION("the chain is replaced whole: a key left out is the default") {
        REQUIRE(b.call("modulation.set_route", json{{"index", b.baseRoutes()}, {"chain", json{{"gain", 2.0}}}}).success);
        CHECK(b.mine().chain.delayMs == 0.0f);
        CHECK(b.mine().chain.gain == 2.0f);
        REQUIRE(b.call("modulation.set_route", json{{"index", b.baseRoutes()}, {"chain", json::object()}}).success);
        CHECK(b.mine().chain.gain == params::ProcessorChain{}.gain);
    }
    SECTION("the target and the source move, and the route binds to the new ones") {
        const auto moved = b.call("modulation.set_route", json{{"index", b.baseRoutes()}, {"target", "test/other"}, {"source", "audio.mid"}});
        REQUIRE(moved.success);
        CHECK(b.mine().target == "test/other");
        CHECK(b.mine().source == "audio.mid");
        CHECK(b.mine().targetParam == b.engine.params().find("test/other"));
    }
    SECTION("the listing reports what the edit wrote") {
        const auto listed = b.call("modulation.list", json::object());
        REQUIRE(listed.success);
        CHECK(listed.value.at("routes")[b.baseRoutes()].at("chain").at("gain").get<double>() == 3.0);
        CHECK(listed.value.at("routes")[b.baseRoutes()].at("op") == "multiply");
    }
}

TEST_CASE("The wait of a route's envelope is set, listed and changed through the route tools", "[api][modulation][adr1574]") {
    Bare b;
    json chain{{"delayMs", 600.0}, {"threshold", "binary"}, {"envelope", "peakhold"}, {"envelopeRefractoryMs", 4000.0}, {"envelopeRearm", 0.25}};
    const json route{{"source", "audio.bass"}, {"target", "test/gain"}, {"chain", chain}};
    REQUIRE(b.call("modulation.create", route).success);
    REQUIRE(b.call("modulation.create_many", json{{"routes", json::array({route})}}).success);
    chain["envelopeRefractoryMs"] = 2500.0;
    chain["envelopeRearm"] = 0.125;
    REQUIRE(b.call("modulation.set_route", json{{"index", b.baseRoutes() + 1}, {"chain", chain}}).success);
    const auto listed = b.call("modulation.list", json{{"target", "test/gain"}});
    REQUIRE(listed.success);
    INFO(listed.value.dump());
    const json& routes = listed.value.at("routes");
    REQUIRE(routes.size() == 2);
    CHECK(routes[0].at("chain").at("envelopeRefractoryMs") == 4000.0);
    CHECK(routes[0].at("chain").at("envelopeRearm") == 0.25);
    CHECK(routes[1].at("chain").at("envelopeRefractoryMs") == 2500.0);
    CHECK(routes[1].at("chain").at("envelopeRearm") == 0.125);
}

TEST_CASE("ADR-2429: a refused modulation.set_route leaves the route exactly as it was", "[api][modulation][adr2429]") {
    Bare b;
    REQUIRE(b.call("modulation.create", json{{"source", "audio.bass"}, {"target", "test/gain"}, {"amount", 0.5},
                                              {"chain", json{{"gain", 2.0}}}}).success);
    const json before = b.call("modulation.list", json::object()).value;
    const auto refuse = [&](json args, const char* want) {
        INFO(args.dump());
        const auto r = b.call("modulation.set_route", args);
        CHECK_FALSE(r.success);
        CHECK(code(r) == want);
        CHECK(b.call("modulation.list", json::object()).value == before);
    };
    refuse({{"index", 400}, {"op", "add"}}, "NOT_FOUND");
    refuse({{"index", b.baseRoutes()}}, "INVALID_ARGUMENTS");                                // nothing to change
    refuse({{"index", b.baseRoutes()}, {"chain", json{{"delay", 5}}}}, "INVALID_ARGUMENTS"); // a key the chain reader does not know
    refuse({{"index", b.baseRoutes()}, {"chain", json{{"gain", "loud"}}}}, "INVALID_ARGUMENTS");
    refuse({{"index", b.baseRoutes()}, {"source", "no.such.signal"}}, "NOT_FOUND");
    refuse({{"index", b.baseRoutes()}, {"target", "no/such/param"}}, "NOT_FOUND");
    refuse({{"index", b.baseRoutes()}, {"component", 2}}, "OUT_OF_RANGE");
    // The bind says no after every check of the tool's own passed: the route goes back.
    refuse({{"index", b.baseRoutes()}, {"target", "crowds/g/density"}, {"chain", json{{"integrate", true}}}}, "CONFLICT");
    CHECK(b.mine().targetParam == b.engine.params().find("test/gain"));
}

TEST_CASE("ADR-2429: a route owned by a subsystem is not edited", "[api][modulation][adr2429]") {
    Bare b;
    REQUIRE(b.call("modulation.create", json{{"source", "audio.bass"}, {"target", "test/gain"}}).success);
    b.mine().fromGraph = true;
    CHECK(code(b.call("modulation.set_route", json{{"index", b.baseRoutes()}, {"op", "add"}})) == "CONFLICT");
}

TEST_CASE("ADR-2429: modulation.set_route is one history entry, and undo and redo put the chain back",
          "[api][modulation][undo][adr2429]") {
    Rig rig("set_route");
    const std::size_t at = rig.engine.modulator().routes().size();
    rig.ok("modulation.create", json{{"source", "audio.bass"}, {"target", "test/gain"}, {"amount", 0.5}});
    const std::size_t entries = rig.undoSize();
    rig.ok("modulation.set_route", json{{"index", at}, {"chain", json{{"delayMs", 80.0}, {"gain", 4.0}}}, {"op", "replace"}});
    REQUIRE(rig.undoSize() == entries + 1);
    CHECK(rig.engine.modulator().routes().at(at).chain.gain == 4.0f);
    REQUIRE(rig.undo());
    CHECK(rig.engine.modulator().routes().at(at).chain.gain == params::ProcessorChain{}.gain);
    CHECK(rig.engine.modulator().routes().at(at).op == params::ModOp::Add);
    REQUIRE(rig.redo());
    CHECK(rig.engine.modulator().routes().at(at).chain.gain == 4.0f);
    CHECK(rig.engine.modulator().routes().at(at).chain.delayMs == 80.0f);
    CHECK(rig.engine.modulator().routes().at(at).op == params::ModOp::Replace);
}

TEST_CASE("ADR-2429: modulation.set_route is held during a show like modulation.create", "[api][modulation][live][adr2429]") {
    const ai::ToolRegistry registry = api::makeCatalogueRegistry();
    const ai::Tool* tool = registry.find("modulation.set_route");
    REQUIRE(tool != nullptr);
    const auto& a = tool->definition.annotations;
    CHECK(a.liveShow == ai::LiveShow::Paused);
    CHECK_FALSE(a.liveShowWhy.empty());
    CHECK(a.mutatesProject);
    CHECK(a.undoable);
    CHECK(*registry.find("modulation.create")->definition.annotations.liveShow == *a.liveShow);
}

// ---- ADR-2429: modulation.create is atomic ----------------------------------------------------------------------------

TEST_CASE("ADR-2429: a modulation.create that does not bind leaves no route behind", "[api][modulation][adr2429]") {
    Bare b;
    const auto before = b.engine.modulator().routes().size();
    SECTION("a route the bind refuses") {
        const auto r = b.call("modulation.create", json{{"source", "audio.bass"}, {"target", "crowds/g/density"},
                                                         {"chain", json{{"integrate", true}}}});
        CHECK_FALSE(r.success);
        CHECK(code(r) == "CONFLICT");
        CHECK(b.engine.modulator().routes().size() == before);
    }
    SECTION("a component the target does not have is refused before anything is added") {
        const auto r = b.call("modulation.create", json{{"source", "audio.bass"}, {"target", "test/gain"}, {"component", 2}});
        CHECK(code(r) == "OUT_OF_RANGE");
        CHECK(b.engine.modulator().routes().size() == before);
    }
    SECTION("a refusal after a good route leaves that route alone") {
        REQUIRE(b.call("modulation.create", json{{"source", "audio.bass"}, {"target", "test/gain"}}).success);
        const auto r = b.call("modulation.create", json{{"source", "audio.mid"}, {"target", "crowds/g/density"},
                                                         {"chain", json{{"integrate", true}}}});
        CHECK_FALSE(r.success);
        REQUIRE(b.engine.modulator().routes().size() == before + 1);
        CHECK(b.mine().targetParam != nullptr);
    }
}

// ---- ADR-2430: the piece is edited through document.patch --------------------------------------------------------------

namespace {

void buildPiece(Rig& rig) {
    rig.ok("sequence.add_marker", json{{"time", 1.0}, {"name", "VERSE"}});
    rig.ok("sequence.add_marker", json{{"time", 5.0}, {"name", "CHORUS"}});
    rig.ok("sequence.add_shot", json{{"name", "wide"}, {"start", 0.0}, {"duration", 4.0}});
    rig.ok("sequence.add_shot", json{{"name", "close"}, {"start", 4.0}, {"duration", 4.0}});
}

json sequenceBlock(Rig& rig) { return rig.engine.projectBlock("sequence"); }

} // namespace

TEST_CASE("ADR-2430: a shot is edited and removed, and a marker removed, by document.patch as one undo entry each",
          "[api][sequence][undo][adr2430]") {
    Rig rig("sequence_patch");
    buildPiece(rig);
    REQUIRE(sequenceBlock(rig).at("shots").size() == 2);
    const auto patch = [&](json ops) {
        return rig.call("document.patch", json{{"document", "project"}, {"patch", std::move(ops)}});
    };

    SECTION("edit a shot's length and name") {
        const json before = sequenceBlock(rig);
        const std::size_t entries = rig.undoSize();
        const auto r = patch(json::array({op("test", "/sequence/shots/1/name", "close"),
                                          op("replace", "/sequence/shots/1/duration", 6.5),
                                          op("replace", "/sequence/shots/1/name", "closer")}));
        INFO(code(r));
        REQUIRE(r.success);
        CHECK(sequenceBlock(rig).at("shots")[1].at("duration").get<double>() == 6.5);
        CHECK(sequenceBlock(rig).at("shots")[1].at("name") == "closer");
        REQUIRE(rig.undoSize() == entries + 1);
        REQUIRE(rig.undo());
        CHECK(sequenceBlock(rig) == before);
        REQUIRE(rig.redo());
        CHECK(sequenceBlock(rig).at("shots")[1].at("name") == "closer");
    }
    SECTION("remove a shot") {
        const json before = sequenceBlock(rig);
        const std::size_t entries = rig.undoSize();
        REQUIRE(patch(json::array({op("test", "/sequence/shots/0/name", "wide"), op("remove", "/sequence/shots/0")})).success);
        CHECK(sequenceBlock(rig).at("shots").size() == 1);
        CHECK(sequenceBlock(rig).at("shots")[0].at("name") == "close");
        REQUIRE(rig.undoSize() == entries + 1);
        REQUIRE(rig.undo());
        CHECK(sequenceBlock(rig) == before);
    }
    SECTION("remove a marker") {
        const json before = sequenceBlock(rig);
        const std::size_t entries = rig.undoSize();
        REQUIRE(patch(json::array({op("test", "/sequence/markers/1/name", "CHORUS"), op("remove", "/sequence/markers/1")})).success);
        CHECK(sequenceBlock(rig).at("markers").size() == 1);
        REQUIRE(rig.undoSize() == entries + 1);
        REQUIRE(rig.undo());
        CHECK(sequenceBlock(rig) == before);
    }
    SECTION("an edit made from a stale read is refused whole by its test") {
        const json before = sequenceBlock(rig);
        const auto r = patch(json::array({op("test", "/sequence/shots/0/name", "close"), op("remove", "/sequence/shots/0")}));
        CHECK_FALSE(r.success);
        CHECK(sequenceBlock(rig) == before);
    }
}

TEST_CASE("ADR-2430: a sequence patch is refused while a show runs, for every client", "[api][sequence][live][adr2430]") {
    app::Engine engine(app::EngineMode::Offline);
    api::LocalHost host(engine);
    bool show = false;
    host.setShowPredicate([&show] { return show; }, [] { return std::optional<double>(5.0); });
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Studio, "studio", "1"};
    o.policy = api::HostPolicy::Live;
    auto s = api::Session::create(std::move(o), host);
    REQUIRE(s.has_value());
    (*s)->pump();
    show = true;
    const auto r = (*s)->call("document.patch", json{{"document", "project"},
                                                      {"patch", json::array({op("remove", "/sequence/shots/0")})}});
    CHECK(code(r) == "BUSY");
}

// ---- ADR-2431: stems and audio are undoable ----------------------------------------------------------------------------

TEST_CASE("ADR-2431: the tools are annotated undoable and project-mutating, and still never run in a show",
          "[api][stems][adr2431]") {
    const ai::ToolRegistry registry = api::makeCatalogueRegistry();
    for (const char* name : {"audio.import_stem", "audio.remove_stem", "asset.import_audio"}) {
        INFO(name);
        const ai::Tool* tool = registry.find(name);
        REQUIRE(tool != nullptr);
        const auto& a = tool->definition.annotations;
        CHECK(a.mutatesProject);
        CHECK_FALSE(a.mutatesSession);
        CHECK(a.undoable);
        CHECK(a.liveShow == ai::LiveShow::Never);
        CHECK_FALSE(a.liveShowWhy.empty());
    }
}

TEST_CASE("ADR-2431: a stem import is one history entry; undo takes it out, redo puts it back, the file stays",
          "[api][stems][undo][adr2431]") {
    Rig rig("stem_undo");
    const fs::path wav = writeWav(rig.read / "drums.wav");
    const std::size_t entries = rig.undoSize();
    rig.ok("audio.import_stem", json{{"file", wav.string()}, {"key", "drums"}, {"role", "drums"}, {"gainDb", 2.0}});
    REQUIRE(rig.engine.stems().size() == 1);
    const fs::path copy = rig.stems() / "drums.wav";
    REQUIRE(fs::exists(copy));
    REQUIRE(rig.undoSize() == entries + 1);

    REQUIRE(rig.undo());
    CHECK(rig.engine.stems().empty());
    CHECK(fs::exists(copy)); // the history never deletes a file: redo finds it
    REQUIRE(rig.redo());
    REQUIRE(rig.engine.stems().size() == 1);
    CHECK(rig.engine.stems()[0].source.key == "drums");
    CHECK(rig.engine.stems()[0].source.gainDb == 2.0f);

    // Removal is one entry as well, and undo puts the stem (its gain and role) back.
    const std::size_t afterImport = rig.undoSize();
    rig.ok("audio.remove_stem", json{{"key", "drums"}});
    CHECK(rig.engine.stems().empty());
    REQUIRE(rig.undoSize() == afterImport + 1);
    REQUIRE(rig.undo());
    REQUIRE(rig.engine.stems().size() == 1);
    CHECK(rig.engine.stems()[0].source.gainDb == 2.0f);
    CHECK(rig.engine.stems()[0].source.role == audio::SourceRole::Drums);
    REQUIRE(rig.redo());
    CHECK(rig.engine.stems().empty());
}

TEST_CASE("ADR-2431: a stem import records no history when it fails", "[api][stems][undo][adr2431]") {
    Rig rig("stem_fail");
    std::ofstream(rig.read / "broken.wav") << "not a wav file";
    const std::size_t entries = rig.undoSize();
    const auto r = rig.call("audio.import_stem", json{{"file", (rig.read / "broken.wav").string()}, {"key", "b"}});
    CHECK_FALSE(r.success);
    CHECK(rig.undoSize() == entries);
    CHECK(rig.engine.stems().empty());
    CHECK_FALSE(fs::exists(rig.stems() / "broken.wav"));
}

TEST_CASE("ADR-2431: inside an explicit transaction a stem import needs no irreversible, and a rollback restores it",
          "[api][stems][transaction][adr2431]") {
    Rig rig("stem_txn");
    const fs::path wav = writeWav(rig.read / "bass.wav");
    api::CallOptions in;
    in.transaction = rig.ok("transaction.begin", json{{"label", "stems"}}).result.at("id").get<std::string>();
    const auto imported = rig.call("audio.import_stem", json{{"file", wav.string()}, {"key", "bass"}}, in);
    INFO(code(imported));
    REQUIRE(imported.success);
    CHECK(imported.warnings.empty()); // no transaction.partial
    const auto status = rig.ok("transaction.status", json::object());
    CHECK(status.result.at("partial") == false);
    const auto back = rig.ok("transaction.rollback", json{{"id", *in.transaction}});
    CHECK(rig.engine.stems().empty());
    CHECK_FALSE(fs::exists(rig.stems() / "bass.wav")); // created in the transaction, named by nothing once restored
    CHECK(back.result.at("notRestored").at("tools").empty());
}

TEST_CASE("ADR-2431: asset.import_audio is one history entry and undo puts the previous track back untouched",
          "[api][audio][undo][adr2431]") {
    Rig rig("audio_undo");
    const fs::path a = writeWav(rig.read / "track.wav", 1.0f, 60.0f);
    rig.ok("asset.import_audio", json{{"file", a.string()}});
    const fs::path first = rig.write / "gaps" / "audio" / "track.wav";
    REQUIRE(fs::exists(first));
    const json firstBlock = rig.engine.projectBlock("assets.audio");
    const auto firstSize = fs::file_size(first);
    REQUIRE_FALSE(firstBlock.is_null());

    // Different bytes under the same name: beside it, never over it.
    fs::create_directories(rig.read / "other");
    const fs::path b = writeWav(rig.read / "other" / "track.wav", 1.5f, 90.0f);
    const std::size_t entries = rig.undoSize();
    const auto second = rig.ok("asset.import_audio", json{{"file", b.string()}});
    CHECK(second.result.at("duplicate") == false);
    CHECK(fs::file_size(first) == firstSize);
    CHECK(fs::exists(rig.write / "gaps" / "audio" / "track-2.wav"));
    REQUIRE(rig.undoSize() == entries + 1);
    const json secondBlock = rig.engine.projectBlock("assets.audio");
    CHECK(secondBlock != firstBlock);

    REQUIRE(rig.undo());
    CHECK(rig.engine.projectBlock("assets.audio") == firstBlock);
    CHECK(fs::file_size(first) == firstSize);
    REQUIRE(rig.redo());
    CHECK(rig.engine.projectBlock("assets.audio") == secondBlock);

    // The same bytes again are the track already there: nothing is copied.
    const auto again = rig.ok("asset.import_audio", json{{"file", a.string()}});
    CHECK(again.result.at("duplicate") == true);
    CHECK_FALSE(fs::exists(rig.write / "gaps" / "audio" / "track-3.wav"));
}

// ---- ADR-2432: light reads ----------------------------------------------------------------------------------------------

TEST_CASE("ADR-2432: audio.get_feeds reads the feeds, the tempo override and the beat anchor without the document",
          "[api][audio][adr2432]") {
    Rig rig("feeds");
    const auto empty = rig.ok("audio.get_feeds", json::object());
    CHECK(empty.result.at("feeds") == json::object());
    CHECK(empty.result.at("tempoOverride").is_null());
    CHECK(empty.result.at("beatAnchor").is_null());

    rig.ok("document.patch",
           json{{"document", "project"},
                {"patch", json::array({op("add", "/feeds/beat", "stem.bass"),
                                       op("add", "/transport/tempo", json{{"bpm", 128.0}, {"source", "user"}, {"anchor", 0.25}})})}});
    const auto r = rig.ok("audio.get_feeds", json::object());
    CHECK(r.result.at("feeds").at("beat") == "stem.bass");
    CHECK(r.result.at("tempoOverride").at("bpm").get<double>() == 128.0);
    CHECK(r.result.at("tempoOverride").at("source") == "user");
    CHECK(r.result.at("beatAnchor").get<double>() == 0.25);
    CHECK(r.result.at("transport").at("tempo").at("bpm").get<double>() == 128.0);
}

TEST_CASE("ADR-2432: audio.get_feeds is a safe read, and sequencer.get_state stays one", "[api][audio][live][adr2432]") {
    const ai::ToolRegistry registry = api::makeCatalogueRegistry();
    for (const char* name : {"audio.get_feeds", "sequencer.get_state"}) {
        INFO(name);
        const ai::Tool* tool = registry.find(name);
        REQUIRE(tool != nullptr);
        CHECK(tool->definition.annotations.readOnly);
        CHECK(tool->definition.annotations.liveShow == ai::LiveShow::Safe);
    }
}

TEST_CASE("ADR-2432: sequencer.get_state reports each track's key times on request", "[api][timeline][adr2432]") {
    Bare b;
    params::Track track;
    track.target = "test/gain";
    for (const auto& [t, v] : {std::pair{1.0, 1.0f}, std::pair{2.5, 2.0f}, std::pair{4.0, 4.0f}}) {
        track.keys.push_back(params::Key{t, params::KeyValue{v, 0.0f, 0.0f, 0.0f}});
    }
    b.engine.timeline().addTrack(std::move(track));
    REQUIRE(b.engine.timeline().bind(b.engine.params()).has_value());
    params::Track other;
    other.target = "test/other";
    other.keys.push_back(params::Key{0.5, params::KeyValue{1.0f, 0.0f, 0.0f, 0.0f}});
    b.engine.timeline().addTrack(std::move(other));

    const auto plain = b.call("sequencer.get_state", json::object());
    REQUIRE(plain.success);
    CHECK_FALSE(plain.value.at("tracks")[0].contains("keyTimes"));
    CHECK(plain.value.at("tracks").size() == 2);

    const auto keyed = b.call("sequencer.get_state", json{{"keys", true}});
    REQUIRE(keyed.success);
    CHECK(keyed.value.at("tracks")[0].at("keyTimes") == json::array({1.0, 2.5, 4.0}));
    // ADR-2434: each key's value and interpolation, in the project file's vocabulary
    const json& details = keyed.value.at("tracks")[0].at("keyDetails");
    REQUIRE(details.size() == 3);
    CHECK(details[1].at("time") == 2.5);
    CHECK(details[1].at("value") == json::array({2.0}));
    CHECK(details[1].at("interp") == "linear");
    CHECK_FALSE(plain.value.at("tracks")[0].contains("keyDetails"));

    const auto one = b.call("sequencer.get_state", json{{"keys", true}, {"target", "test/other"}});
    REQUIRE(one.success);
    REQUIRE(one.value.at("tracks").size() == 1);
    CHECK(one.value.at("tracks")[0].at("keyTimes") == json::array({0.5}));
}

TEST_CASE("ADR-2434: a tool's history entry carries its catalogue title, never its dotted name", "[api][adr2434]") {
    const ai::ToolRegistry registry = api::makeCatalogueRegistry();
    for (const ai::Tool* tool : registry.all()) {
        INFO(tool->definition.name);
        CHECK_FALSE(tool->definition.title.empty());
        CHECK(tool->definition.title.find('.') == std::string::npos);
        CHECK(tool->definition.title != tool->definition.name);
    }
}
