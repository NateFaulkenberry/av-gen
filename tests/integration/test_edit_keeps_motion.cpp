// An edit changes what it changes (ADR-3248): the characters, the signals and the particles that it does not name carry on
// as if it had not been made, while the piece plays and after a scrub.

#include <catch2/catch_approx.hpp>
#include "contact/recorder.hpp"
#include "ai/transaction.hpp"
#include "api/session.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "core/log.hpp"
#include "core/time.hpp"
#include "scene/composition.hpp"
#include "support/contact_answers.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

struct Playing {
    app::Engine engine;
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> session;
    app::EditSystem edits;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;
    FixedStepClock clock{60.0}; // the rate a scrub steps at

    explicit Playing(const fs::path& piece, app::EngineMode mode = app::EngineMode::Offline) : engine(mode) {
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        o.permissions.readRoots = {fs::path(AVGEN_SOURCE_DIR) / "tests/fixtures", fs::path(AVGEN_SOURCE_DIR) / "assets"};
        o.permissions.writeRoots = {testsupport::processTempDir()};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        session = std::move(*made);
        session->pump();
        const auto opened = piece.string().ends_with(".scene.json") ? engine.loadFile(piece) : engine.loadProject(piece);
        INFO((opened ? std::string{} : opened.error().message));
        REQUIRE(opened.has_value());
        edits.attach(&engine);
        sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, session->transactionSink());
        REQUIRE(session->setTransactionSink(sink.get()).has_value());
    }
    ~Playing() { static_cast<void>(session->setTransactionSink(nullptr)); }

    void frames(int n) {
        for (int i = 0; i < n; ++i) {
            const FrameTime t = engine.tick(clock);
            engine.setViewport(640, 360);
            engine.update(t);
        }
    }
    void scrub(double seconds) {
        clock.restartAt(seconds);
        engine.seekSeconds(seconds);
    }
    void call(const char* tool, const json& args) {
        const auto r = session->call(tool, args);
        INFO(tool << ": " << (r.error ? r.error->message : "ok"));
        REQUIRE(r.success);
    }

    // What is drawn, by what it belongs to. Numbers are compared to the bit.
    [[nodiscard]] std::map<std::string, std::uint64_t> drawn() {
        std::map<std::string, std::uint64_t> out;
        const auto mix = [&](const std::string& name, std::uint64_t v) {
            std::uint64_t& h = out.try_emplace(name, 1469598103934665603ull).first->second;
            h = (h ^ v) * 1099511628211ull;
        };
        const auto put = [&](const std::string& name, float v) { mix(name, std::bit_cast<std::uint32_t>(v)); };
        const auto vec = [&](const std::string& name, const glm::vec3& v) { put(name, v.x), put(name, v.y), put(name, v.z); };
        const auto mat = [&](const std::string& name, const glm::mat4& m) {
            for (int i = 0; i < 16; ++i) {
                put(name, m[i / 4][i % 4]);
            }
        };
        const scene::Scene& scene = engine.scene();
        for (const scene::SkinnedRig& rig : scene.rigs) {
            for (const glm::mat4& m : rig.palette) {
                mat("pose of " + rig.name, m);
            }
            for (const glm::mat4& m : rig.previousPalette) {
                mat("pose before of " + rig.name, m);
            }
        }
        for (const scene::Entity& e : scene.entities) {
            mat("place of " + e.name, e.transform.matrix());
            vec("glow of " + e.name, e.material.emissiveColor * e.material.emissiveIntensity);
            put("glow of " + e.name, e.visible ? 1.0f : 0.0f);
        }
        // In the order they are drawn in: where two surfaces lie at one depth, the first is seen.
        const auto raw = [&](const std::string& name, const void* from, std::size_t bytes) {
            const auto* b = static_cast<const unsigned char*>(from);
            std::uint64_t h = bytes;
            for (std::size_t i = 0; i < bytes; i += sizeof(std::uint64_t)) {
                std::uint64_t word = 0;
                std::memcpy(&word, b + i, std::min(bytes - i, sizeof(word)));
                h = (h ^ word) * 1099511628211ull;
                h ^= h >> 29;
            }
            mix(name, h);
        };
        const auto look = [&](const std::string& name, const scene::Material& m) {
            vec(name, m.baseColor);
            vec(name, m.emissiveColor);
            vec(name, {m.emissiveIntensity, m.roughness, m.metallic});
            vec(name, {m.opacity, m.normalScale, m.heightDepth});
            raw(name, m.program.data(), m.program.size());
        };
        for (std::size_t i = 0; i < scene.entities.size(); ++i) {
            const scene::Entity& e = scene.entities[i];
            const std::string at = fmt::format("drawn {}: ", i);
            raw(at + "name", e.name.data(), e.name.size());
            mix(at + "mesh", e.mesh);
            look(at + "look of " + e.name, e.material);
        }
        for (std::size_t i = 0; i < scene.meshes.size(); ++i) {
            const scene::MeshData& m = scene.meshes[i];
            raw(fmt::format("mesh {}", i), m.vertices.data(), m.vertices.size() * sizeof(m.vertices[0]));
            raw(fmt::format("mesh {}", i), m.indices.data(), m.indices.size() * sizeof(m.indices[0]));
        }
        for (std::size_t i = 0; i < scene.procedurals.size(); ++i) {
            const scene::ProceduralGeometry& g = scene.procedurals[i];
            const std::string at = fmt::format("copies {} ", i);
            raw(at + "name", g.name.data(), g.name.size());
            look(at + "look of " + g.name, g.material);
            raw(at + "of " + g.name, g.instances.data(), g.instances.size() * sizeof(g.instances[0]));
            mix(at + "mesh of " + g.name, g.meshHash);
        }
        for (const scene::ParticleSystem& p : scene.particles) {
            vec("particles " + p.name, p.position);
            vec("particles " + p.name, p.extent);
            vec("particles " + p.name, {p.spawnRate, p.burst, p.enabled ? 1.0f : 0.0f});
        }
        for (const scene::PunctualLight& l : scene.lights) {
            vec("light " + l.name, l.position);
            vec("light " + l.name, l.color * l.intensity);
        }
        for (const auto& p : engine.params().ordered()) {
            for (std::size_t i = 0; i < p->componentCount(); ++i) {
                put("value " + p->path(), p->finalComponent(i));
            }
        }
        for (const auto& [name, list] : {std::pair{"leaning now", &scene.presses.now}, std::pair{"leaning before", &scene.presses.before}}) {
            mix(name, list->size());
            for (const contact::Press& p : *list) {
                vec(name, {p.at.x, p.at.y, p.radius});
                vec(name, {p.along.x, p.along.y, p.amount});
            }
        }
        if (const contact::Recorder* const contacts = engine.composition()->contacts(); contacts != nullptr) {
            const contact::ContactLog& log = contacts->log();
            // A live transport adds its steps up, and a replay multiplies them: the same second, but for its last bits.
            const auto second = [&](const std::string& name, double at) {
                mix(name, at < 1.0e9 ? static_cast<std::uint64_t>(std::llround(at * 1.0e6)) : ~0ull);
            };
            for (std::size_t i = 0; i < log.records().size(); ++i) {
                const contact::Record& r = log.records()[i];
                const std::string name = "touched " + log.name(r.other);
                second(name, r.begin);
                second(name, r.end);
                vec(name, r.point);
                mix(name, static_cast<std::uint32_t>(r.instance));
            }
            for (std::size_t i = 0; i < log.path().size(); ++i) {
                vec("went", log.path()[i].position);
                second("went", log.path()[i].at);
            }
        }
        for (const params::ModRoute& r : engine.modulator().routes()) {
            put("route " + r.source + " to " + r.target, r.lastOutput);
        }
        return out;
    }
};

std::string changes(const std::map<std::string, std::uint64_t>& want, const std::map<std::string, std::uint64_t>& got) {
    std::string out;
    std::size_t n = 0;
    for (const auto& [name, h] : want) {
        const auto it = got.find(name);
        if (it == got.end() || it->second != h) {
            out += ++n <= 12 ? name + "; " : "";
        }
    }
    return n > 12 ? fmt::format("{}and {} more", out, n - 12) : out;
}

} // namespace

TEST_CASE("What an edit does not name carries on, while the piece plays and after a scrub", "[api][undo][seek][adr3248]") {
    const char* const real = std::getenv("AVGEN_KEEPS_MOTION"); // a project of the repository instead
    fs::path piece;
    std::string goes = "bush";
    if (real != nullptr) {
        piece = fs::path(AVGEN_SOURCE_DIR) / real;
    } else {
        json doc = test::contacts::clearing();
        json shrub = *std::find_if(doc["nodes"].begin(), doc["nodes"].end(), [](const json& n) { return n["name"] == "bush"; });
        shrub["name"] = "shrub";
        shrub["position"] = {-20.0, 0.0, -20.0};
        doc["nodes"].push_back(shrub);
        doc["nodes"].push_back({{"name", "motes"}, {"kind", "particles"}, {"particles", {{"spawnRate", 200.0}, {"capacity", 512}}}});
        piece = test::contacts::scratch() / "carries-on.scene.json";
        std::ofstream(piece) << doc.dump(1);
    }
    using Do = std::function<void(Playing&)>;
    const Do add = [](Playing& p) { p.call("scene.create_node", {{"kind", "group"}, {"name", "extra"}}); };
    const Do undo = [](Playing& p) { REQUIRE(p.edits.history().undo(p.engine).ok()); };
    std::vector<std::pair<const char*, std::vector<Do>>> arms = {
        {"added", {add}},
        {"added and undone", {add, undo}},
        {"added and deleted", {add, [](Playing& p) { p.call("scene.delete_node", {{"name", "extra"}}); }}},
    };
    arms.push_back({"added by a patch", {[](Playing& p) {
        p.call("document.patch", {{"document", "scene"}, {"patch", {{{"op", "add"}, {"path", "/nodes/-"}, {"value", {{"name", "extra"}, {"kind", "group"}}}}}}});
    }}});
    if (real == nullptr) {
        arms.push_back({"a plant deleted", {[&](Playing& p) { p.call("scene.delete_node", {{"name", goes}}); }}});
        arms.push_back({"a plant deleted and put back", {[&](Playing& p) { p.call("scene.delete_node", {{"name", goes}}); }, undo}});
    }
    for (const auto& [name, steps] : arms) {
        DYNAMIC_SECTION(name) {
            Playing left(piece);
            Playing right(piece);
            if (real == nullptr) {
                for (Playing* p : {&left, &right}) { // a smoothed signal, and angles a rebuild spells as 0, 109, 0
                    auto* turn = p->engine.params().findAs<glm::vec3>("nodes/shrub/rotation");
                    REQUIRE(turn != nullptr);
                    turn->setBase({180.0f, 71.0f, 180.0f});
                    p->call("signal.create_source", {{"kind", "lfo"}, {"name", "breath"}});
                    params::ModRoute glow{.source = "lfo.breath", .target = "nodes/shrub/emissiveBoost"};
                    glow.chain.attackMs = 4000.0f;
                    p->engine.modulator().addRoute(glow);
                    p->engine.rebind();
                }
            }
            left.frames(150);
            right.frames(150);
            REQUIRE(changes(left.drawn(), right.drawn()) == "");
            for (const Do& step : steps) {
                step(right);
            }
            bool scrubbed = std::string_view(name).find("plant") == std::string_view::npos;
            const auto same = [&](const std::string& when) {
                auto want = left.drawn();
                if (std::string_view(name) == "a plant deleted") {
                    std::erase_if(want, [&](const auto& e) { return e.first.find(goes) != std::string::npos || e.first.starts_with("drawn ") || e.first.starts_with("mesh ") ||
                               e.first.starts_with("copies "); // the rest move up a place
                    });
                }
                if (!scrubbed) { // what touched the plant that went is forgotten until the piece is gone over again
                    want.erase("touched " + goes);
                }
                const std::string differ = changes(want, right.drawn());
                INFO(when);
                CHECK(differ == "");
                return differ.empty();
            };
            for (int i = 0; i < 40; ++i) {
                left.frames(1);
                right.frames(1);
                if (!same(fmt::format("{} frames on", i + 1))) {
                    break; // the first says it
                }
            }
            left.scrub(1.5);
            right.scrub(1.5);
            scrubbed = true;
            for (int i = 0; i < 5; ++i) {
                left.frames(1);
                right.frames(1);
                if (!same(fmt::format("{} frames after a scrub", i + 1))) {
                    break;
                }
            }
        }
    }
}

// A live transport moves on before the frame is worked out, so the frame after a patch must still know the last one's second.
TEST_CASE("A patch keeps the drawn pose while the piece plays live", "[api][transport][adr3249]") {
    const fs::path piece = test::contacts::scratch() / "plays-live.scene.json";
    std::ofstream(piece) << test::contacts::clearing().dump(1);
    Playing left(piece, app::EngineMode::Live);
    Playing right(piece, app::EngineMode::Live);
    for (Playing* p : {&left, &right}) {
        REQUIRE(p->engine.play().has_value());
        p->frames(150);
    }
    REQUIRE(left.engine.transport().positionSeconds() > 2.0);
    REQUIRE(changes(left.drawn(), right.drawn()) == "");
    right.call("document.patch", {{"document", "scene"}, {"patch", {{{"op", "add"}, {"path", "/nodes/-"}, {"value", {{"name", "extra"}, {"kind", "group"}}}}}}});
    for (int i = 0; i < 40; ++i) {
        left.frames(1);
        right.frames(1);
        INFO(i + 1 << " frames on");
        REQUIRE(changes(left.drawn(), right.drawn()) == "");
    }
}

// After an edit, a second is the same played to, scrubbed to and played to from part-way.
TEST_CASE("After an edit a play, a scrub and a start from part-way agree on what touched what", "[api][seek][determinism][adr3251]") {
    const fs::path piece = test::contacts::scratch() / "agrees.scene.json";
    std::ofstream(piece) << test::contacts::clearing().dump(1);
    const auto edit = [](Playing& p) {
        p.call("scene.create_node", {{"kind", "group"}, {"name", "extra"}});
        p.call("scene.delete_node", {{"name", "extra"}});
    };
    const auto touched = [](Playing& p) {
        auto all = p.drawn();
        std::erase_if(all, [](const auto& e) { return !e.first.starts_with("touched ") && e.first != "went" && e.first != "leaning now"; });
        return all;
    };
    Playing played(piece);
    played.frames(150);
    edit(played);
    played.frames(90);
    const double at = played.engine.transport().positionSeconds();
    const auto want = touched(played);
    REQUIRE(want.size() > 3);
    for (const double from : {at, 2.0}) {
        INFO("from " << from);
        Playing other(piece);
        other.frames(30);
        edit(other);
        other.frames(1);
        other.scrub(from);
        for (int i = 0; i < 400 && (i == 0 || other.engine.transport().positionSeconds() < at - 1e-6); ++i) {
            other.frames(1);
        }
        REQUIRE(other.engine.transport().positionSeconds() == Catch::Approx(at).margin(1e-6));
        CHECK(changes(want, touched(other)) == "");
    }
}

// Footprints are of contacts, so an edit takes those on what it changed and no others (ADR-3246, ADR-3251).
TEST_CASE("An edit leaves the footprints on ground it did not change", "[api][undo][seek][determinism][adr3246][adr3251]") {
    json doc = test::contacts::clearing();
    doc["contacts"] = json::parse(R"json({"rules": [
        {"name": "prints", "when": {"kind": "foot", "with": "ground"}, "do": [{"mark": {"depth": 0.05, "rim": 0.01, "wet": 0.5, "dries": 3}}]}]})json");
    const fs::path piece = test::contacts::scratch() / "printed.scene.json";
    std::ofstream(piece) << doc.dump(1);
    const auto marks = [](Playing& p) {
        std::vector<std::array<float, 10>> out;
        for (const scene::ContactMark& m : p.engine.composition()->scene().answers.marks) {
            out.push_back({m.at.x, m.at.y, m.at.z, m.along.x, m.along.y, m.length, m.width, m.depth, m.wet, m.glow});
        }
        return out;
    };
    const auto call = [](const char* tool, json args) { return [=](Playing& p) { p.call(tool, args); }; };
    const std::function<void(Playing&)> undo = [](Playing& p) { REQUIRE(p.edits.history().undo(p.engine).ok()); };
    const std::vector<std::pair<const char*, std::vector<std::function<void(Playing&)>>>> arms{
        {"a prop added", {call("scene.create_node", {{"kind", "group"}, {"name", "extra"}})}},
        {"a plant deleted", {call("scene.delete_node", {{"name", "bush"}})}},
        {"a plant deleted and put back", {call("scene.delete_node", {{"name", "bush"}}), undo}},
    };
    for (const auto& [name, steps] : arms) {
        DYNAMIC_SECTION(name) {
            Playing left(piece);
            Playing right(piece);
            left.frames(240);
            right.frames(240);
            REQUIRE(marks(left).size() > 10);
            for (const auto& step : steps) {
                step(right);
            }
            for (int i = 0; i < 120; ++i) {
                left.frames(1);
                right.frames(1);
                INFO(i + 1 << " frames on");
                REQUIRE(marks(right) == marks(left));
            }
            left.scrub(3.0);
            right.scrub(3.0);
            left.frames(1);
            right.frames(1);
            CHECK(marks(right) == marks(left));
        }
    }
    SECTION("the ground deleted") {
        // Its prints go with it, and an undo and a scrub have them all again.
        Playing p(piece);
        Playing left(piece);
        p.frames(240);
        left.frames(240);
        REQUIRE(marks(p).size() > 10);
        p.call("scene.delete_node", {{"name", "clearing"}});
        p.frames(1);
        CHECK(marks(p).empty());
        undo(p);
        p.scrub(3.0);
        left.scrub(3.0);
        p.frames(1);
        left.frames(1);
        CHECK(marks(p) == marks(left));
    }
    SECTION("the ground lowered") {
        // The scene is read again and replayed to the playhead, so the prints are at once those of a play on that ground.
        std::size_t ground = 0;
        while (doc["nodes"][ground]["name"] != "clearing") {
            ++ground;
        }
        constexpr float kDown = -0.02f;
        Playing p(piece);
        p.frames(240);
        const std::size_t had = marks(p).size();
        REQUIRE(had > 10);
        p.call("document.patch", {{"document", "scene"}, {"patch", {{{"op", "add"}, {"path", "/nodes/" + std::to_string(ground) + "/position"}, {"value", {0.0, kDown, 0.0}}}}}});
        p.frames(1);
        CHECK(marks(p).size() == had);
        const auto low = [&] {
            const auto all = marks(p);
            return std::all_of(all.begin(), all.end(), [](const auto& m) { return std::abs(m[1] - kDown) < 0.003f; });
        };
        CHECK(low());
        p.frames(120);
        CHECK(marks(p).size() > 2);
        CHECK(low());
        const double here = p.engine.transport().positionSeconds();
        p.scrub(here);
        p.frames(1);
        CHECK(marks(p).size() > 10);
        CHECK(low());
        // A play that is taken there from the start has the same ones.
        Playing again(piece);
        again.call("document.patch", {{"document", "scene"}, {"patch", {{{"op", "add"}, {"path", "/nodes/" + std::to_string(ground) + "/position"}, {"value", {0.0, kDown, 0.0}}}}}});
        again.scrub(here);
        again.frames(1);
        CHECK(marks(p) == marks(again));
        REQUIRE(p.edits.history().undo(p.engine).ok());
        p.scrub(here);
        p.frames(1);
        const auto back = marks(p);
        CHECK(std::all_of(back.begin(), back.end(), [](const auto& m) { return std::abs(m[1]) < 0.003f; }));
    }
}
