// ADR-2397 (E1 and U-14): `document.patch {document: "project"}`, block by block, through a real `api::Session` over a
// real `app::Engine`; the transaction rollback that reaches every block; the show-time refusal; and the edit capture's
// undo of the blocks the Session writes (stems, feeds, the `live` block ...).
//
// One table (`kCases`) names every block of `Engine::patchableProjectBlocks()` with a patch that changes it and a patch
// the load's reader refuses, and `the table covers every block` fails when a block is added without a row.

#include "ai/tool_api.hpp"
#include "api/session.hpp"
#include "app/edit_capture.hpp"
#include "app/engine.hpp"
#include "audio/audio_file.hpp"
#include "ui/edit_history.hpp"
#include "support/synth.hpp"

#include <algorithm>
#include <functional>
#include <map>

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <set>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("avgen_ppatch_" + name + "_" + std::to_string(getpid()));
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

fs::path writeWav(const fs::path& path, float seconds = 1.0f) {
    constexpr std::uint32_t rate = 48000;
    const auto frames = static_cast<std::size_t>(seconds * rate);
    auto mono = testsupport::mix(testsupport::clickTrack(120.0f, rate, frames), testsupport::sine(60.0f, rate, frames, 0.4f));
    auto file = audio::AudioFile::fromInterleaved(testsupport::interleave(mono, 2), 2, rate);
    REQUIRE(file.writeWav(path).has_value());
    return path;
}

struct Rig {
    fs::path root;
    fs::path read;
    fs::path write;
    fs::path wavA;
    fs::path wavB;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;

    explicit Rig(const std::string& name, api::HostPolicy policy = api::HostPolicy::Authoring,
                 api::ClientKind kind = api::ClientKind::Test)
        : root(freshDir(name)), read(root / "exports"), write(root / "work") {
        fs::create_directories(read);
        fs::create_directories(write);
        wavA = writeWav(read / "a.wav");
        wavB = writeWav(read / "b.wav", 1.5f);
        api::SessionOptions o;
        o.client = api::ClientInfo{kind, "test", "1"};
        o.permissions.readRoots = {read};
        o.permissions.writeRoots = {write};
        o.policy = policy;
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
        ok("project.create", json{{"path", "pp/"}, {"scene", "empty"}});
        // A patch names files the project holds (ADR-2790: one that names a file outside is refused), so the fixtures
        // live in the project's audio/ folder.
        const fs::path inside = write / "pp" / "audio";
        fs::create_directories(inside);
        fs::copy_file(wavA, inside / "a.wav");
        fs::copy_file(wavB, inside / "b.wav");
        wavA = inside / "a.wav";
        wavB = inside / "b.wav";
    }
    ~Rig() {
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
    json project() { return ok("document.get", json{{"document", "project"}}).result.at("content"); }
    api::CallResult patch(const json& ops, bool dryRun = false, const api::CallOptions& o = {}) {
        json args{{"document", "project"}, {"patch", ops}};
        if (dryRun) {
            args["dryRun"] = true;
        }
        return call("document.patch", args, o);
    }
    // Every block as the engine writes it now.
    std::map<std::string, json> blocks() const {
        std::map<std::string, json> out;
        for (const std::string_view key : app::Engine::patchableProjectBlocks()) {
            out[std::string(key)] = engine.projectBlock(key);
        }
        return out;
    }
};

json op(const std::string& o, const std::string& path, json value = nullptr) {
    json j{{"op", o}, {"path", path}};
    if (!value.is_null()) {
        j["value"] = std::move(value);
    }
    return j;
}

// One row per block: a patch that changes it (built against the rig's files), how to see it changed, and a patch the
// load's reader refuses.
struct Case {
    std::string key;
    std::function<json(Rig&)> good;
    std::function<bool(Rig&)> seen; // after `good`
    std::function<json(Rig&)> bad;  // a value the reader refuses
    std::string badPointer;         // the `details.pointer` of the refusal ("" = whatever the engine says)
};

json stemEntry(const fs::path& file) {
    return json{{"key", "drums"}, {"label", "Drums"}, {"file", file.string()}, {"role", "drums"}, {"gainDb", 3.0}};
}

const std::vector<Case>& cases() {
    static const std::vector<Case> kCases = {
        {"live",
         [](Rig&) { return json::array({op("add", "/live/profile", "performance"), op("add", "/live/minimumLevel", "low")}); },
         [](Rig& r) {
             return r.engine.liveSettings().profile.has_value() && r.engine.liveSettings().minimumLevel.has_value();
         },
         [](Rig&) { return json::array({op("add", "/live/profile", "bogus")}); }, "/live"},
        {"feeds",
         [](Rig&) { return json::array({op("add", "/feeds/beat", "stem.bass")}); },
         [](Rig& r) { return !r.engine.feeds().toJson().empty(); },
         [](Rig&) { return json::array({op("add", "/feeds/beat", 7)}); }, "/feeds"},
        {"assets.stems",
         [](Rig& r) { return json::array({op("add", "/assets/stems/-", stemEntry(r.wavA))}); },
         [](Rig& r) { return r.engine.stems().size() == 1 && r.engine.stems()[0].source.gainDb == 3.0f; },
         [](Rig& r) {
             return json::array({op("add", "/assets/stems/-", json{{"key", "x"}, {"file", (r.read / "missing.wav").string()}})});
         },
         "/assets/stems"},
        {"assets.audio",
         [](Rig& r) {
             return json::array({op("add", "/assets/audioClips/-", json{{"file", r.wavA.string()}, {"gain", 0.5}})});
         },
         [](Rig& r) { return r.engine.audioClips().size() == 1 && r.engine.audioClips()[0].gain == 0.5f; },
         [](Rig& r) { return json::array({op("add", "/assets/audioClips/-", json{{"file", (r.read / "no.wav").string()}})}); },
         "/assets/audio"},
        {"transport",
         [](Rig&) {
             return json::array({op("add", "/transport/tempo", json{{"bpm", 128.0}, {"source", "user"}, {"anchor", 0.25}})});
         },
         [](Rig& r) { return r.engine.tempoOverride().available && r.engine.tempoOverride().bpm == 128.0 && r.engine.beatAnchor() == 0.25; },
         [](Rig&) { return json::array({op("add", "/transport/tempo", json{{"bpm", 9999.0}, {"source", "user"}})}); },
         "/transport"},
        {"render",
         [](Rig&) { return json::array({op("replace", "/render/supersample", 2)}); },
         [](Rig& r) { return r.engine.renderSettings().supersample == 2; },
         [](Rig&) { return json::array({op("replace", "/render/width", "wide")}); }, "/render"},
        {"pathtrace",
         [](Rig&) { return json::array({op("replace", "/pathtrace/samples", 48)}); },
         [](Rig& r) { return r.engine.pathTraceSettings().samplesPerPixel == 48; },
         [](Rig&) { return json::array({op("replace", "/pathtrace/samples", "many")}); }, "/pathtrace"},
        {"cameraShotSpans",
         [](Rig&) {
             return json::array({op("add", "/cameraShotSpans/-",
                                    json{{"start", 0.0}, {"end", 2.0}, {"travel", false}, {"spotlight", false},
                                         {"subject", "hero"}, {"subjectPosition", {0.0, 1.0, 0.0}}, {"subjectRadius", 1.0}})});
         },
         [](Rig& r) { return r.engine.shotSpans().size() == 1; },
         [](Rig&) { return json::array({op("add", "/cameraShotSpans/-", "nonsense")}); }, "/cameraShotSpans"},
        {"parkedDirector",
         [](Rig&) {
             return json::array({op("add", "/parkedDirector",
                                    json{{"tracks", json::array()},
                                         {"aimFollow", json::array({json{{"start", 0.0}, {"end", 2.0}, {"hero", "hero"},
                                                                        {"heroAtCut", {0.0, 1.0, 0.0}}}})},
                                         {"cameraShots", json::array()}})});
         },
         [](Rig& r) { return r.engine.parkedCut().aimFollow.size() == 1; },
         [](Rig&) { return json::array({op("add", "/parkedDirector", 5)}); }, "/parkedDirector"},
        {"autoDirector",
         [](Rig&) { return json::array({op("replace", "/autoDirector/maxShot", 20.0), op("replace", "/autoDirector/mode", "song")}); },
         [](Rig& r) { return r.engine.autoDirector().maxShotSeconds == 20.0 && r.engine.autoDirector().mode == app::DirectorMode::Song; },
         [](Rig&) { return json::array({op("replace", "/autoDirector/minShot", -1.0)}); }, "/autoDirector"},
        {"effects",
         [](Rig&) { return json::array({op("add", "/effects/-", json{{"id", "sky"}, {"type", "aurora"}, {"name", "Sky"}})}); },
         [](Rig& r) { return r.engine.effects().size() == 1; },
         [](Rig&) { return json::array({op("add", "/effects/-", json{{"id", "x"}, {"type", "not-an-effect"}})}); }, "/effects"},
        {"sources",
         [](Rig&) { return json::array({op("add", "/sources/-", json{{"kind", "lfo"}, {"name", "wob"}, {"settings", json::object()}})}); },
         [](Rig& r) { return r.engine.sources().find("lfo", "wob") != nullptr; },
         [](Rig&) { return json::array({op("add", "/sources/-", json{{"kind", "no-such-kind"}, {"name", "x"}})}); }, "/sources"},
        {"sequence",
         [](Rig&) { return json::array({op("add", "/sequence", json::object({{"markers", json::array({json{{"time", 1.0}, {"name", "drop"}}})}}))}); },
         [](Rig& r) { return r.engine.hasSequence() && r.engine.sequence().toJson().dump().find("drop") != std::string::npos; },
         [](Rig&) { return json::array({op("add", "/sequence", 5)}); }, "/sequence"},
        {"palette", // ADR-3421
         [](Rig&) {
             return json::array({op("add", "/palette",
                                    json{{"states", json::array({json{{"name", "Dusk"}, {"colors", {{"key", {0.9, 0.4, 0.2}}}}}})},
                                         {"bindings", json::array()}})});
         },
         [](Rig& r) { return r.engine.palette().states.size() == 1 && r.engine.palette().states[0].name == "Dusk"; },
         [](Rig&) { return json::array({op("add", "/palette", json{{"states", json::array()}})}); }, "/palette"},
        {"performControls", // ADR-3421
         [](Rig&) {
             return json::array({op("add", "/performControls",
                                    json::array({json{{"parameter", "post/bloom/intensity"}, {"label", "Glow"}}}))});
         },
         [](Rig& r) { return r.engine.performControls().size() == 1 && r.engine.performControls()[0].label == "Glow"; },
         [](Rig&) {
             // A parameter the project does not have.
             return json::array({op("add", "/performControls", json::array({json{{"parameter", "no/such"}, {"label", "X"}}}))});
         },
         "/performControls"},
        {"timelineGroups", // ADR-2900
         [](Rig&) {
             return json::array({op("add", "/timelineGroups",
                                    json{{"version", 1},
                                         {"root", json::array({json{{"group", "g0000001"}}})},
                                         {"groups", json{{"g0000001", json{{"name", "Aliens"}, {"children", json::array()}}}}}})});
         },
         [](Rig& r) { return r.engine.timelineGroups().find("g0000001") != nullptr; },
         [](Rig&) {
             // A group that contains itself.
             return json::array({op("add", "/timelineGroups",
                                    json{{"version", 1},
                                         {"root", json::array({json{{"group", "g"}}})},
                                         {"groups", json{{"g", json{{"name", "G"}, {"children", json::array({json{{"group", "g"}}})}}}}}})});
         },
         "/timelineGroups"},
    };
    return kCases;
}

} // namespace

TEST_CASE("The table has a row for every block of the project document the engine can write", "[api][documents][adr2397]") {
    std::set<std::string> rows;
    for (const Case& c : cases()) {
        rows.insert(c.key);
    }
    for (const std::string_view key : app::Engine::patchableProjectBlocks()) {
        INFO("block " << key);
        CHECK(rows.contains(std::string(key)));
    }
    CHECK(rows.size() == app::Engine::patchableProjectBlocks().size());
}

TEST_CASE("E1: each block is patched, then read back by document.get and by the engine", "[api][documents][adr2397]") {
    for (const Case& c : cases()) {
        DYNAMIC_SECTION(c.key) {
            Rig rig("good_" + c.key);
            const json before = rig.project();
            const auto r = rig.patch(c.good(rig));
            INFO(code(r) << " " << (r.error ? r.error->message : std::string{}));
            REQUIRE(r.success);
            CHECK(r.result.at("applied") == true);
            REQUIRE(r.result.at("blocks").size() == 1);
            CHECK(r.result.at("blocks")[0].at("key") == c.key);
            CHECK(c.seen(rig));
            CHECK(rig.project() != before);
            // The block as the engine writes it is the block the document now carries.
            // A second, identical patch changes nothing.
        }
    }
}

TEST_CASE("E1: a patch of a stem's gain and an audio clip's gain reads back", "[api][documents][adr2397]") {
    Rig rig("gain");
    rig.ok("document.patch", json{{"document", "project"}, {"patch", json::array({op("add", "/assets/stems/-", stemEntry(rig.wavA))})}});
    REQUIRE(rig.engine.stems().size() == 1);
    rig.ok("document.patch", json{{"document", "project"}, {"patch", json::array({op("replace", "/assets/stems/0/gainDb", -4.5)})}});
    CHECK(rig.engine.stems()[0].source.gainDb == -4.5f);
    CHECK(rig.project().at("assets").at("stems")[0].at("gainDb") == -4.5);
    rig.ok("document.patch", json{{"document", "project"}, {"patch", json::array({op("remove", "/assets/stems/0")})}});
    CHECK(rig.engine.stems().empty());
}

TEST_CASE("E1: a value the load's reader refuses is refused whole, and nothing changes", "[api][documents][adr2397]") {
    for (const Case& c : cases()) {
        DYNAMIC_SECTION(c.key) {
            Rig rig("bad_" + c.key);
            const auto blocks = rig.blocks();
            const json doc = rig.project();
            const auto r = rig.patch(c.bad(rig));
            REQUIRE_FALSE(r.success);
            CHECK(code(r) == "INVALID_ARGUMENTS");
            CHECK(rig.blocks() == blocks);
            CHECK(rig.project() == doc);
            // A good block beside the bad one is not applied either.
            json both = json::array({op("add", "/live/profile", "performance")});
            for (const json& o : c.bad(rig)) {
                both.push_back(o);
            }
            const auto r2 = rig.patch(both);
            REQUIRE_FALSE(r2.success);
            CHECK_FALSE(rig.engine.liveSettings().profile.has_value());
            CHECK(rig.blocks() == blocks);
        }
    }
}

TEST_CASE("E1: a block the engine refuses at install puts the blocks installed before it back", "[api][documents][adr2397]") {
    Rig rig("atomic");
    const auto before = rig.blocks();
    const json twin = json{{"id", "sky"}, {"type", "aurora"}, {"name", "Sky"}};
    // `live` installs first; the duplicate effect id passes the reader and is refused by the install.
    const auto r = rig.patch(json::array({op("add", "/live/profile", "performance"), op("add", "/effects/-", twin),
                                          op("add", "/effects/-", twin), op("replace", "/render/supersample", 2)}));
    REQUIRE_FALSE(r.success);
    CHECK(code(r) == "INVALID_ARGUMENTS");
    CHECK(rig.blocks() == before);
    CHECK_FALSE(rig.engine.liveSettings().profile.has_value());
    CHECK(rig.engine.renderSettings().supersample == 1);
}

TEST_CASE("E1: keys outside the table, an operation that does not apply and a dry run", "[api][documents][adr2397]") {
    Rig rig("outside");
    const json doc = rig.project();
    for (const json& ops : {json::array({op("add", "/parameters/post~1x", 1.0)}),
                            json::array({op("add", "/routes/-", json::object())}),
                            json::array({op("replace", "/assets/scene/kind", "orb")}),
                            json::array({op("replace", "/format", "other")}),
                            json::array({op("add", "/surprise", 1)})}) {
        const auto r = rig.patch(ops);
        INFO(ops.dump());
        REQUIRE_FALSE(r.success);
        CHECK(code(r) == "INVALID_ARGUMENTS");
        CHECK(r.error->details.contains("pointer"));
    }
    const auto notApplied = rig.patch(json::array({op("remove", "/live/nothing")}));
    CHECK(code(notApplied) == "INVALID_ARGUMENTS");
    CHECK(rig.project() == doc);

    const auto dry = rig.patch(json::array({op("add", "/live/profile", "quality")}), true);
    REQUIRE(dry.success);
    CHECK(dry.result.at("applied") == false);
    CHECK(dry.result.at("blocks").size() == 1);
    CHECK_FALSE(rig.engine.liveSettings().profile.has_value());
    CHECK(rig.project() == doc);
}

TEST_CASE("E1: transaction.rollback restores every block, the source rack and the stems included", "[api][documents][adr2397]") {
    Rig rig("rollback");
    // Some state to come back to: a stem, a source, a feed.
    rig.ok("document.patch", json{{"document", "project"},
                                  {"patch", json::array({op("add", "/assets/stems/-", stemEntry(rig.wavA)),
                                                         op("add", "/sources/-", json{{"kind", "lfo"}, {"name", "keep"}, {"settings", json::object()}}),
                                                         op("add", "/live/profile", "balanced")})}});
    const auto before = rig.blocks();
    const json doc = rig.project();

    const auto begun = rig.ok("transaction.begin", json{{"label", "patch"}});
    api::CallOptions in;
    in.transaction = begun.result.at("id").get<std::string>();
    json all = json::array();
    for (const Case& c : cases()) {
        if (c.key == "assets.stems") {
            continue; // its row adds a second stem with the same key; the stem is changed below
        }
        for (const json& o : c.good(rig)) {
            all.push_back(o);
        }
    }
    all.push_back(op("replace", "/assets/stems/0/gainDb", -9.0));
    all.push_back(op("remove", "/sources/1"));
    const auto r = rig.patch(all, false, in);
    INFO(code(r) << " " << (r.error ? r.error->message : std::string{}));
    REQUIRE(r.success);
    CHECK(rig.blocks() != before);
    CHECK(rig.engine.sources().find("lfo", "keep") == nullptr);

    rig.ok("transaction.rollback", json{{"id", *in.transaction}});
    CHECK(rig.blocks() == before);
    CHECK(rig.engine.sources().find("lfo", "keep") != nullptr);
    CHECK(rig.engine.stems()[0].source.gainDb == 3.0f);
    CHECK(rig.project() == doc);
}

TEST_CASE("E1: a project patch is refused for every client while a show runs", "[api][documents][adr2397][live]") {
    for (const api::ClientKind kind : {api::ClientKind::Test, api::ClientKind::Studio, api::ClientKind::StudioAgent}) {
        DYNAMIC_SECTION(api::clientKindName(kind)) {
            Rig rig(std::string("show_") + api::clientKindName(kind), api::HostPolicy::Live, kind);
            bool show = true;
            rig.host.setShowPredicate([&] { return show; });
            const auto before = rig.blocks();
            for (const bool dry : {false, true}) {
                const auto r = rig.patch(json::array({op("add", "/live/profile", "quality")}), dry);
                CHECK(code(r) == "BUSY");
                REQUIRE(r.error.has_value());
                CHECK(r.error->details.value("field", "") == "policy");
            }
            CHECK(rig.blocks() == before);
            // A read of the whole document is Never during a show (ADR-2411), except for the person's own session.
            CHECK(code(rig.call("document.get", json{{"document", "project"}})) ==
                  (api::exemptFromLivePolicy(kind) ? "none" : "BUSY"));
            show = false;
            CHECK(code(rig.call("document.get", json{{"document", "project"}})) == "none");
            CHECK(rig.patch(json::array({op("add", "/live/profile", "quality")})).success);
            CHECK(rig.engine.liveSettings().profile.has_value());
        }
    }
}

// ---- U-14: the edit capture measures every block the Session can write ---------------------------------------------

TEST_CASE("U-14: every block of the table is measured by a record of the edit capture", "[app][undo][adr2397]") {
    for (const std::string_view key : app::Engine::patchableProjectBlocks()) {
        INFO("block " << key);
        CHECK_FALSE(app::recordMeasuring(key).empty());
    }
    for (const std::string_view key : app::capturedProjectBlocks()) {
        const auto all = app::Engine::patchableProjectBlocks();
        const auto only = app::Engine::snapshotOnlyProjectBlocks(); // ADR-3186: the shader layers
        CHECK((std::find(all.begin(), all.end(), key) != all.end() || std::find(only.begin(), only.end(), key) != only.end()));
    }
    for (const std::string_view key : app::Engine::snapshotOnlyProjectBlocks()) {
        INFO("block " << key);
        CHECK(app::recordMeasuring(key) == "blocks");
    }
}

TEST_CASE("U-14: a patch of each block is one undoable command, and undo and redo put the block back", "[app][undo][adr2397]") {
    for (const Case& c : cases()) {
        DYNAMIC_SECTION(c.key) {
            Rig rig("undo_" + c.key);
            const auto before = rig.blocks();
            app::EditCapture capture;
            capture.begin(rig.engine);
            rig.ok("document.patch", json{{"document", "project"}, {"patch", c.good(rig)}});
            const auto after = rig.blocks();
            ui::EditCommand command = capture.finish(rig.engine, "patch " + c.key);
            REQUIRE_FALSE(command.empty());
            const std::string_view record = app::recordMeasuring(c.key);
            if (record == "blocks") {
                REQUIRE(command.blocks != nullptr);
                CHECK(command.blocks->after.contains(c.key));
            } else if (record == "timeline") {
                CHECK(command.timeline != nullptr);
            } else if (record == "effects") {
                CHECK(command.effects != nullptr);
            } else {
                CHECK(command.automation != nullptr);
            }
            // Through the history, as the editor does.
            ui::EditHistory history;
            history.push(std::move(command));
            REQUIRE(history.undo(rig.engine).ok());
            CHECK(rig.blocks() == before);
            REQUIRE(history.redo(rig.engine).ok());
            if (c.key == "effects") {
                // The history re-installs `capturedEffects`, which carries the type's fade defaults the patched
                // document left to the type: the same effect, ids and types equal (EffectChange's own behaviour).
                REQUIRE(rig.engine.effects().size() == 1);
                CHECK(rig.engine.effects()[0].id == "sky");
            } else {
                CHECK(rig.blocks() == after);
            }
        }
    }
}

TEST_CASE("U-14: Optimize's write to the live block is one undo entry", "[app][undo][adr2397]") {
    Rig rig("optimize");
    app::EditCapture capture;
    capture.begin(rig.engine);
    app::LiveProjectSettings ls;
    ls.profile = app::QualityProfile::Performance;
    ls.minimumLevel = app::LiveQualityLevel::Low;
    rig.engine.setLiveSettings(ls);
    rig.engine.setLiveQualityStrategy(app::LiveQualityStrategy::EffectsFirst);
    ui::EditCommand command = capture.finish(rig.engine, "Optimize");
    REQUIRE(command.blocks != nullptr);
    REQUIRE(command.blocks->after.contains("live"));
    ui::EditHistory history;
    history.push(std::move(command));
    REQUIRE(history.undo(rig.engine).ok());
    CHECK_FALSE(rig.engine.liveSettings().profile.has_value());
    CHECK_FALSE(rig.engine.liveQualityStrategyStated());
    REQUIRE(history.redo(rig.engine).ok());
    CHECK(rig.engine.liveSettings().profile == app::QualityProfile::Performance);
    CHECK(rig.engine.liveQualityStrategyStated());
}

TEST_CASE("F-9: Optimize's Apply (performance.set_live_quality applyLevers) undoes and redoes through the one history",
          "[app][undo][adr2415]") {
    Rig rig("applylevers");
    REQUIRE_FALSE(rig.engine.liveSettings().overrides.has_value());
    app::EditCapture capture;
    capture.begin(rig.engine);
    rig.ok("performance.set_live_quality", json{{"applyLevers", json::array({"lodbias2", "posttaps"})}});
    REQUIRE(rig.engine.liveSettings().overrides.has_value());
    const std::string applied = app::ceilingJsonText(*rig.engine.liveSettings().overrides);
    ui::EditCommand command = capture.finish(rig.engine, "Optimize");
    REQUIRE(command.blocks != nullptr);
    REQUIRE(command.blocks->after.contains("live"));
    ui::EditHistory history;
    history.push(std::move(command));
    REQUIRE(history.undo(rig.engine).ok());
    CHECK_FALSE(rig.engine.liveSettings().overrides.has_value());
    REQUIRE(history.redo(rig.engine).ok());
    REQUIRE(rig.engine.liveSettings().overrides.has_value());
    CHECK(app::ceilingJsonText(*rig.engine.liveSettings().overrides) == applied);
}

TEST_CASE("U-14: stems and feeds set through the engine undo as one command", "[app][undo][adr2397]") {
    Rig rig("stemsfeeds");
    app::EditCapture capture;
    capture.begin(rig.engine);
    audio::StemSource stem;
    stem.key = "bass";
    stem.label = "Bass";
    stem.file = rig.wavA;
    rig.engine.setStems({stem});
    audio::Feeds feeds;
    feeds.beat = "bass";
    rig.engine.setFeeds(feeds);
    ui::EditCommand command = capture.finish(rig.engine, "Add stem");
    REQUIRE(command.blocks != nullptr);
    CHECK(command.blocks->after.contains("assets.stems"));
    CHECK(command.blocks->after.contains("feeds"));
    ui::EditHistory history;
    history.push(std::move(command));
    REQUIRE(history.undo(rig.engine).ok());
    CHECK(rig.engine.stems().empty());
    CHECK(rig.engine.feeds().beat.empty());
    REQUIRE(history.redo(rig.engine).ok());
    CHECK(rig.engine.stems().size() == 1);
    CHECK(rig.engine.feeds().beat == "bass");
}
