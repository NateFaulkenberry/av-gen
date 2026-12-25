// What a session is after a save (ADR-3278). A save that writes the scene into another folder may have to read it again,
// and none of that may show: a piece saved while it plays goes on as one that was not.
//
// Two sessions are made alike and played to the same moment. One saves; then both play on, and every frame is compared.

#include "api/session.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "assets/image.hpp"
#include "audio/audio_file.hpp"
#include "entity/entity.hpp"
#include "scene/composition.hpp"
#include "seq/timeline_groups.hpp"
#include "support/temp_dir.hpp"
#include "ui/world_edit.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <numbers>
#include <string>
#include <vector>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

void put(const fs::path& file, const json& document) {
    fs::create_directories(file.parent_path());
    std::ofstream(file) << document.dump(2);
}

constexpr int kFps = 30;
constexpr const char* kExposure = "camera/exposure/compensation";

// A project whose scene is in a folder of its own and names a profile in another. A walker crosses the scene, the song's
// level drives the exposure and the walker's size, a cue moves a node, a keyed track moves another. With `pictures` a material
// of the scene uses a picture too, and a save that moves the scene has to read it again; else only the profile's name changes.
struct Piece {
    fs::path root;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;
    app::EditSystem edits;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;
    ui::Selection selection;
    int frame = -1;

    explicit Piece(const std::string& name, bool pictures = false) {
        root = fs::weakly_canonical(testsupport::processTempDir()) / ("session_after_save_" + name);
        fs::remove_all(root);
        put(root / "piece" / "entities" / "walker.profile.json",
            json{{"format", "avgen-entity-profile"},
                 {"seed", 7},
                 {"behaviors", json::array({json{{"kind", "wander"}, {"speed", 2.0}, {"radius", 12.0}}})}});
        const auto node = [](const char* called) { return json{{"name", called}, {"kind", "group"}}; };
        json still = node("still");
        still["locked"] = true;
        json scene{{"format", "avgen-scene"},
                 {"version", 1},
                 {"nodes", json::array({node("walker"), still, node("keyed")})},
                 {"entities", json::array({json{{"name", "walker"}, {"node", "walker"}, {"profile", "../entities/walker.profile.json"}}})}};
        if (pictures) {
            fs::create_directories(root / "piece" / "pictures");
            REQUIRE(assets::writePng(root / "piece" / "pictures" / "grain.png", 1, 1, std::vector<std::uint8_t>{90, 90, 90, 255}).has_value());
            scene["materialPrograms"] = json::array({json{{"name", "grain"},
                                                          {"ops", json::array({json{{"kind", "input"}, {"input", "worldPosition"}, {"dst", 1}}})},
                                                          {"textures", json::array({json{{"name", "grain"}, {"path", "../pictures/grain.png"}}})}}});
        }
        put(root / "piece" / "scenes" / "piece.scene.json", scene);
        std::vector<float> song(16000 * 12);
        for (std::size_t i = 0; i < song.size(); ++i) {
            const double t = static_cast<double>(i) / 16000.0;
            song[i] = static_cast<float>((0.4 + 0.35 * std::sin(2.0 * std::numbers::pi * 0.7 * t)) * std::sin(2.0 * std::numbers::pi * 220.0 * t));
        }
        fs::create_directories(root / "piece" / "audio");
        REQUIRE(audio::AudioFile::fromInterleaved(std::move(song), 1, 16000).writeWav(root / "piece" / "audio" / "song.wav").has_value());
        put(root / "piece" / "piece.json",
            json{{"format", "avgen-project"},
                 {"version", 1},
                 {"assets", {{"audio", "audio/song.wav"}, {"scene", {{"kind", "composition"}, {"path", "scenes/piece.scene.json"}}}}}});
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Studio, "test", "1"};
        o.permissions.readRoots = {root};
        o.permissions.writeRoots = {root};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
        ok("project.open", json{{"path", (root / "piece" / "piece.json").string()}});
        REQUIRE(engine.composition() != nullptr);
        edits.attach(&engine);
        sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, s->transactionSink());
        REQUIRE(s->setTransactionSink(sink.get()).has_value());
        author();
    }
    ~Piece() {
        static_cast<void>(s->setTransactionSink(nullptr));
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    json ok(const std::string& tool, const json& args) {
        const auto r = s->call(tool, args);
        INFO(tool << ": " << r.toWire().dump());
        REQUIRE(r.success);
        return r.result;
    }

    void author() {
        params::ModRoute level;
        level.source = "audio.rms";
        level.target = kExposure;
        level.amount = 2.0f;
        level.chain.attackMs = 200.0f; // it carries what came before into the next frame
        level.chain.decayMs = 900.0f;
        engine.modulator().addRoute(level);
        params::ModRoute off = level;
        off.target = "camera/fov";
        off.enabled = false;
        engine.modulator().addRoute(off);
        params::Preset away;
        away.name = "away";
        away.values = {{"nodes/still/position", {9.0f, 0.0f, 0.0f}}};
        engine.presets().add(away);
        params::Cue cue;
        cue.time = 2.0;
        cue.name = "out";
        cue.preset = "away";
        cue.morphSeconds = 2.5; // still on its way when the save comes
        engine.timeline().addCue(cue);
        engine.rebind();
        for (const double t : {0.0, 6.0}) {
            ok("sequencer.add_keyframe", json{{"target", "nodes/keyed/position"}, {"time", t}, {"value", {t, 0.0, 0.0}}});
        }
        seq::TimelineGroups groups;
        seq::TrackGroup held;
        held.name = "Held";
        held.locked = true;
        groups.groups.emplace("g1", held);
        groups.root.push_back(seq::GroupMember{std::string(seq::kMemberGroup), "g1"});
        ok("document.patch", json{{"document", "project"},
                                  {"patch", json::array({json{{"op", "add"}, {"path", "/timelineGroups"}, {"value", groups.toJson()}}})}});
        // The project cannot hold this one, so a save writes the scene.
        ok("document.patch", json{{"document", "scene"},
                                  {"patch", json::array({json{{"op", "add"}, {"path", "/wind"}, {"value", {{"speed", 1.2}}}}})}});
        ok("parameter.set", json{{"path", "nodes/walker/scale"}, {"value", {1.5, 1.5, 1.5}}});
        selection.set(std::vector<std::string>{"walker", "still"});
        engine.transport().play();
        engine.setSeekFrameRate(kFps); // as a render at this rate does
    }

    void playTo(double seconds, const std::function<void()>& eachFrame = {}) {
        while (frame < static_cast<int>(seconds * kFps)) {
            ++frame;
            FrameTime t;
            t.renderTime = static_cast<double>(frame) / kFps;
            t.deltaTime = frame == 0 ? 0.0 : 1.0 / kFps;
            t.frameIndex = static_cast<std::uint64_t>(frame);
            engine.update(t);
            if (eachFrame) {
                eachFrame();
            }
        }
    }

    // What is drawn: every parameter as this frame has it, and where every node stands.
    json picture() {
        json out = json::object();
        for (const params::IParameter* p : engine.params().ordered()) {
            for (std::size_t c = 0; c < p->componentCount(); ++c) {
                out[p->path()].push_back(p->finalComponent(c));
            }
        }
        const scene::Composition& comp = *engine.composition();
        for (const auto& node : comp.nodes()) {
            const glm::vec3 at = comp.nodeWorldTransform(*node).position;
            out["stands/" + node->name] = {at.x, at.y, at.z};
        }
        return out;
    }

    // What the person has in front of them, apart from the picture and the unsaved marker.
    json desk() {
        json out;
        json routes = json::array();
        for (const params::ModRoute& r : engine.modulator().routes()) {
            const params::IParameter* target = engine.params().find(r.target);
            routes.push_back({{"source", r.source}, {"target", r.target}, {"enabled", r.enabled}, {"amount", r.amount}, {"last", r.lastOutput},
                              {"bound", target != nullptr && r.targetParam == target}});
        }
        out["routes"] = std::move(routes);
        out["timeline"] = engine.timeline().toJson();
        json tracks = json::array();
        for (const params::Track& track : engine.timeline().tracks()) {
            tracks.push_back({{"target", track.target}, {"bound", track.param != nullptr && track.param == engine.params().find(track.target)}});
        }
        out["tracks"] = std::move(tracks);
        out["playhead"] = engine.transport().positionSeconds();
        out["playing"] = engine.transport().isPlaying();
        out["groups"] = engine.timelineGroups().toJson();
        out["locked"] = engine.composition()->findNode("still")->locked;
        ui::Selection held = selection;
        out["selectionLost"] = held.retainOnly(*engine.composition());
        out["selected"] = held.nodes();
        out["undo"] = edits.history().undoSize();
        out["redo"] = edits.history().redoSize();
        out["presets"] = engine.presets().presets().size();
        return out;
    }
};

std::string differences(const json& want, const json& got) {
    std::string out;
    for (const json& op : json::diff(want, got)) {
        out += op.dump().substr(0, 200) + "\n";
    }
    return out;
}

// The values that differ by more than a rounding, the largest first in the text.
std::string moved(const json& want, const json& got) {
    std::string out;
    for (const auto& [name, values] : want.items()) {
        if (!got.contains(name) || got.at(name).size() != values.size()) {
            out += name + " is gone\n";
            continue;
        }
        for (std::size_t i = 0; i < values.size(); ++i) {
            const double a = values[i].get<double>();
            const double b = got.at(name)[i].get<double>();
            if (std::abs(a - b) > 1e-3 * std::max(1.0, std::abs(a))) {
                out += fmt::format("{}[{}]: {} became {}\n", name, i, a, b);
            }
        }
    }
    return out;
}

} // namespace

TEST_CASE("A piece saved while it plays goes on as one that was not", "[saveas][api][project][adr3278]") {
    struct Way {
        const char* name;
        bool saves;
        std::function<void(Piece&)> run;
    };
    const auto refusedAt = [](const char* step) {
        return [step](Piece& piece) {
            app::Engine::SaveAsOptions options;
            options.checkpoint = [step](std::string_view at) { return at == step ? fail("stopped here") : Result<void>{}; };
            REQUIRE_FALSE(piece.engine.saveProjectAs(piece.root / "other" / "copy.json", options).has_value());
        };
    };
    const std::vector<Way> ways{
        {"Save As", true, [](Piece& piece) { piece.ok("project.save_as", json{{"path", (piece.root / "other" / "copy.json").string()}}); }},
        {"Save, which moves the scene", true, [](Piece& piece) {
             piece.ok("project.save", json::object());
             REQUIRE(piece.engine.compositionPath() == piece.root / "piece" / "piece.scene.json");
         }},
        {"Save As, refused before a file is written", false, [](Piece& piece) {
             put(piece.root / "other" / "copy.json", json{{"somebody", "else's"}});
             REQUIRE_FALSE(piece.s->call("project.save_as", json{{"path", (piece.root / "other" / "copy.json").string()}}).success);
         }},
        {"Save As, refused after the scene was read again", false, refusedAt("session")},
        {"Save As, refused at the last file", false, refusedAt("project")},
    };
    for (const bool pictures : {false, true}) for (const Way& way : ways) {
        DYNAMIC_SECTION(way.name << (pictures ? ", a scene that is read again" : ", a scene that stays")) {
            Piece piece("saved", pictures);
            Piece other("not_saved", pictures);
            piece.playTo(3.0); // the walker has set off, the cue is half way
            other.playTo(3.0);
            REQUIRE(moved(other.picture(), piece.picture()) == ""); // they are alike, or the case shows nothing
            const json start = piece.picture();
            REQUIRE(piece.engine.revisions().dirty());
            for (const char* name : {"stands/walker", "stands/still"}) {
                REQUIRE(std::abs(start.at(name)[0].get<double>()) + std::abs(start.at(name)[2].get<double>()) > 0.5);
            }
            const json before = piece.desk();
            REQUIRE(before.at("routes")[0].at("bound") == true);
            REQUIRE(before.at("playing") == true);

            const std::size_t stored = piece.engine.composition()->entityWorld().checkpointStats().count;
            const scene::Composition* open = piece.engine.composition();
            way.run(piece);
            if (!pictures) { // the scene that is open stays, with the positions it has stored for the scrubber
                CHECK(piece.engine.composition() == open);
                CHECK(piece.engine.composition()->entityWorld().checkpointStats().count == stored);
            } else if (way.saves) {
                REQUIRE(piece.engine.composition() != open); // or the case shows nothing
            }

            CHECK(piece.engine.revisions().dirty() == !way.saves);
            CHECK(differences(before, piece.desk()) == "");
            std::string wrong;
            std::vector<json> want;
            other.playTo(5.0, [&] { want.push_back(other.picture()); });
            std::size_t i = 0;
            piece.playTo(5.0, [&] {
                if (wrong.empty()) {
                    wrong = moved(want.at(i), piece.picture());
                    if (!wrong.empty()) {
                        wrong = fmt::format("{} frame(s) after the save:\n{}", i + 1, wrong);
                    }
                }
                ++i;
            });
            CHECK(wrong == "");
            CHECK(differences(other.desk(), piece.desk()) == "");
            // The piece did go on: the walker walked, the song drove the exposure, the cue and the track moved their nodes.
            const std::string went = moved(start, piece.picture());
            for (const char* name : {"stands/walker", kExposure, "stands/still", "stands/keyed"}) {
                INFO(name);
                CHECK(went.find(name) != std::string::npos);
            }

            // Every edit made before the save can still be taken back, and made again.
            while (piece.edits.history().canUndo()) {
                REQUIRE(piece.edits.history().undo(piece.engine).ok());
            }
            CHECK_FALSE(piece.engine.composition()->toJson().contains("wind"));
            CHECK(piece.engine.composition()->toJson().at("entities").size() == 1);
            while (piece.edits.history().canRedo()) {
                REQUIRE(piece.edits.history().redo(piece.engine).ok());
            }
            CHECK(piece.engine.composition()->toJson().at("wind").at("speed").get<float>() == 1.2f);
        }
    }
}

TEST_CASE("After a save the characters stand where the saved project puts them, and move when something they depend on changes",
          "[saveas][entity][adr3278]") {
    Piece piece("scrubbed");
    piece.playTo(1.0);
    piece.engine.seekSeconds(3.0);
    REQUIRE(piece.engine.composition()->entityWorld().checkpointStats().count > 0);
    piece.ok("project.save_as", json{{"path", (piece.root / "other" / "copy.json").string()}});
    const auto stands = [](app::Engine& engine, double at) {
        engine.seekSeconds(at);
        FrameTime t;
        t.renderTime = at;
        engine.update(t);
        const scene::Composition& comp = *engine.composition();
        return comp.nodeWorldTransform(*comp.findNode("walker")).position;
    };
    // What the saved project has when it is opened with nothing stored.
    const auto afresh = [&](double at) {
        app::Engine engine(app::EngineMode::Offline);
        REQUIRE(engine.loadProject(piece.root / "other" / "copy.json").has_value());
        engine.setSeekFrameRate(kFps);
        engine.update(FrameTime{});
        return stands(engine, at);
    };
    const auto near = [](glm::vec3 a, glm::vec3 b) { return glm::length(a - b) < 1e-4f; };
    const glm::vec3 before = stands(piece.engine, 4.0);
    CHECK(piece.engine.composition()->entityWorld().lastSeekWork().restoredFrom >= 0.0); // from a stored position
    CHECK(near(before, afresh(4.0)));
    CHECK(near(stands(piece.engine, 2.5), afresh(2.5)));

    REQUIRE(glm::length(before) > 0.5f); // it has walked
    params::IParameter* speed = piece.engine.params().find("entity/walker/wander/speed");
    REQUIRE(speed != nullptr);
    piece.ok("parameter.set", json{{"path", speed->path()}, {"value", speed->baseComponent(0) * 0.5f}});
    const glm::vec3 slower = stands(piece.engine, 4.0);
    CHECK_FALSE(near(slower, before));
    CHECK(piece.engine.composition()->entityWorld().checkpointStats().invalidations > 0);
    piece.engine.composition()->entityWorld().dropCheckpoints();
    CHECK(near(slower, stands(piece.engine, 4.0))); // the same with nothing stored
}
