// What touched what (ADR-3231, ADR-3232): the log is the same however a second is reached, it says what a thing is
// made of from the names a model came with, and nothing that reads it is known to what writes it.

#include "app/engine.hpp"
#include "assets/asset_registry.hpp"
#include "contact/recorder.hpp"
#include "contact/surface_name.hpp"
#include "core/time.hpp"
#include "entity/entity.hpp"
#include "params/modulation.hpp"
#include "params/parameter_set.hpp"
#include "scene/animation.hpp"
#include "scene/composition.hpp"
#include "scene/procedural.hpp"
#include "signals/signal_bus.hpp"
#include "support/contact_clearing.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

using namespace avgen;
using contact::ContactLog;
using contact::Kind;
using contact::Record;
using contact::State;
using contact::With;
namespace fs = std::filesystem;
using nlohmann::json;
using test::contacts::clearing;
using test::contacts::scratch;

namespace {

struct Stage {
    params::ParameterSet params;
    params::Modulator modulator;
    signals::SignalBus bus;
    std::unique_ptr<assets::AssetRegistry> registry;
    std::unique_ptr<scene::Composition> comp;
    double fps;
    long long frame = 0;

    explicit Stage(const json& doc, double rate = 60.0) : fps(rate) {
        registry = std::make_unique<assets::AssetRegistry>(scratch());
        auto loaded = scene::Composition::fromJson(doc, *registry);
        INFO((loaded ? std::string{} : loaded.error().message));
        REQUIRE(loaded.has_value());
        comp = std::move(*loaded);
        comp->attach(params, modulator);
        comp->setViewport(640, 360);
        comp->scene().detailLimits = scene::DetailLimits::offlineDefault();
        comp->setContactRecording(true);
    }
    void tick(bool landing = false) {
        FrameTime time;
        time.renderTime = static_cast<double>(frame) / fps;
        time.deltaTime = frame == 0 || landing ? 0.0 : 1.0 / fps;
        time.frameIndex = static_cast<std::uint64_t>(frame);
        params.resetFinals();
        comp->updateBehaviour(time, bus);
        comp->update(time);
        ++frame;
    }
    void playThrough(long long last) {
        while (frame <= last) {
            tick();
        }
    }
    void seekTo(long long target) {
        comp->seekWithDirector(static_cast<double>(target) / fps, params, entity::SeekBudget{.rate = fps}, 1.0 / fps);
        frame = target;
        tick(true);
    }
    [[nodiscard]] const ContactLog& log() const { return comp->contacts()->log(); }
};

std::string firstDifference(const ContactLog& a, const ContactLog& b) {
    std::ostringstream out;
    out << a.records().size() << " and " << b.records().size() << " contacts, " << a.path().size() << " and "
        << b.path().size() << " path samples";
    for (std::size_t i = 0; i < std::min(a.records().size(), b.records().size()); ++i) {
        const Record& x = a.records()[i];
        const Record& y = b.records()[i];
        if (!(x == y) || a.idOf(x) != b.idOf(y)) {
            out << "; first at " << i << ": " << a.idOf(x) << " with " << a.name(x.other) << " " << x.begin << ".." << x.end
                << " against " << b.idOf(y) << " with " << b.name(y.other) << " " << y.begin << ".." << y.end;
            break;
        }
    }
    return out.str();
}

std::size_t count(const ContactLog& log, const auto& fn) {
    std::size_t n = 0;
    for (std::size_t i = 0; i < log.records().size(); ++i) {
        n += fn(log.records()[i]) ? 1u : 0u;
    }
    return n;
}

} // namespace

TEST_CASE("what touched what is the same after a play, a scrub and a render from part-way",
          "[contact][seek][determinism][adr3231]") {
    for (const bool terrain : {false, true}) {
        for (const double fps : {60.0, 24.0}) {
            const json doc = clearing(terrain);
            Stage play(doc, fps);
            Stage seek(doc, fps);
            Stage range(doc, fps);
            seek.playThrough(5);
            const auto at = [&](double seconds) { return static_cast<long long>(std::llround(seconds * fps)); };
            range.seekTo(at(3.0) + 1);
            for (const double s : {1.0, 2.4, 5.0, 9.7, 14.0}) {
                play.playThrough(at(s));
                seek.seekTo(at(s));
                INFO((terrain ? "terrain" : "imported ground") << ", " << fps << " frames a second, " << s << " s: "
                                                               << firstDifference(play.log(), seek.log()));
                CHECK(play.log() == seek.log());
                if (s > 4.0) {
                    range.playThrough(at(s));
                    INFO("from part-way: " << firstDifference(play.log(), range.log()));
                    CHECK(play.log() == range.log());
                }
            }
            // Back to a second whose checkpoint has been passed, and on again to one past the end.
            Stage early(doc, fps);
            early.playThrough(at(2.4));
            seek.seekTo(at(2.4));
            CHECK(early.log() == seek.log());
            seek.seekTo(at(14.0));
            CHECK(play.log() == seek.log());

            // The subject: everybody walked, and things were brushed and left again.
            for (const char* name : {"ash", "birch", "cedar"}) {
                INFO(name);
                const contact::NameId who = play.log().findName(name);
                CHECK(count(play.log(), [&](const Record& r) { return r.entity == who && r.kind == Kind::Foot && r.state == State::Touched && !r.open(); }) >= 8);
            }
            CHECK(count(play.log(), [&](const Record& r) { return r.with == With::Plant && !r.open(); }) >= 5);
        }
    }
}

TEST_CASE("a render, which first seeks to its start, records what a play records", "[contact][seek][determinism][adr3231]") {
    Stage play(clearing());
    Stage render(clearing());
    play.playThrough(300);
    render.comp->seekWithDirector(0.0, render.params, entity::SeekBudget{.rate = 60.0}, 1.0 / 60.0);
    CHECK(render.log().records().empty()); // no clip has been asked for: the first frame records itself
    render.playThrough(300);
    INFO(firstDifference(play.log(), render.log()));
    CHECK(play.log() == render.log());
}

TEST_CASE("who is there to be touched is a matter of the second, not of the last frame shown", "[contact][seek][determinism][adr3231]") {
    // A director hides a body, or shows one, and the values it left are still there when the next seek begins.
    Stage fresh(clearing());
    Stage shown(clearing());
    fresh.seekTo(600);
    shown.seekTo(900);
    for (const char* path : {"nodes/ash/visible", "nodes/bush/visible"}) {
        params::IParameter* const visible = shown.params.find(path);
        REQUIRE(visible != nullptr);
        visible->setFinalComponent(0, 0.0f);
    }
    shown.seekTo(600);
    CHECK(shown.comp->contacts()->plants().size() == fresh.comp->contacts()->plants().size());
    INFO(firstDifference(fresh.log(), shown.log()));
    CHECK(fresh.log() == shown.log());

    // One that starts hidden touches nothing until it is shown, and then it does.
    json doc = clearing();
    for (json& n : doc["nodes"]) {
        if (n["name"] == "ash") {
            n["visible"] = false;
        }
    }
    Stage late(doc);
    const auto touches = [&] {
        const ContactLog& log = late.log();
        return count(log, [&](const Record& r) { return log.name(r.entity) == "ash" || log.name(r.other) == "ash"; });
    };
    late.playThrough(300);
    CHECK(touches() == 0);
    late.params.find("nodes/ash/visible")->setBaseComponent(0, 1.0f);
    late.playThrough(700);
    CHECK(touches() > 4);
}

TEST_CASE("a character that is taken and shown again touches nothing while it is gone, and is shown again as a play shows it",
          "[contact][seek][determinism][adr3230][adr3231]") {
    json doc = clearing(true);
    for (json& n : doc["nodes"]) {
        if (n["name"] == "ash") { // feet that hold still for a whole step, which is what a pose remembers
            n["animation"]["contacts"] = {"mixamorig:LeftFoot", "mixamorig:RightFoot"};
            for (const std::string side : {"Left", "Right"}) {
                n["animation"]["layers"].push_back({{"name", side}, {"kind", "foot"}, {"drive", "ground"}, {"footLock", 1.0}, {"footLockMode", "stance"},
                                                    {"chain", {"mixamorig:" + side + "UpLeg", "mixamorig:" + side + "Leg", "mixamorig:" + side + "Foot"}}});
            }
        }
    }
    const auto step = [](const char* kind, const char* name, double seconds) { return json{{"kind", kind}, {"name", name}, {"duration", seconds}}; };
    doc["staging"] = {{"actors", {{{"name", "ghost"}, {"body", "ash"}}}},
                      {"scenarios", {{{"name", "vanish"}, {"actor", "ghost"}, {"autoStart", true}, {"maxCycles", 1},
                                      {"beats", {{{"name", "go"},
                                                  {"cues", {{{"role", "actor"},
                                                             {"steps", {step("wait", "a", 4.0), json{{"kind", "hide"}, {"name", "b"}}, step("wait", "c", 7.0),
                                                                        json{{"kind", "show"}, {"name", "d"}}, step("wait", "e", 1.0)}}}}}}}}}}}};
    struct Look {
        bool shown = false;
        std::vector<glm::mat4> palette, before;
        std::size_t presses = 0;
        std::size_t touches = 0;
    };
    const auto look = [](const Stage& s) {
        Look out;
        const scene::CompositionNode* const ash = s.comp->findNode("ash");
        REQUIRE(ash != nullptr);
        out.shown = s.params.find("nodes/ash/visible")->finalComponent(0) >= 0.5f;
        out.palette = s.comp->scene().rigs[ash->rigs.front()].palette;
        out.before = s.comp->scene().rigs[ash->rigs.front()].previousPalette;
        out.presses = s.comp->scene().presses.now.size();
        const ContactLog& log = s.log();
        out.touches = count(log, [&](const Record& r) { return log.name(r.entity) == "ash" || log.name(r.other) == "ash"; });
        return out;
    };
    std::vector<Look> played;
    Stage play(doc);
    while (play.frame <= 900) {
        play.tick();
        played.push_back(look(play));
    }
    long long gone = 0;
    while (played[static_cast<std::size_t>(gone)].shown) {
        REQUIRE(++gone < 900);
    }
    long long back = gone;
    while (!played[static_cast<std::size_t>(back)].shown) {
        REQUIRE(++back < 900);
    }
    REQUIRE(back - gone > 330); // longer than anything it bent takes to rise
    const auto at = [&](long long f) -> const Look& { return played[static_cast<std::size_t>(f)]; };
    CHECK(at(gone).touches > 4);
    CHECK(at(back - 1).touches == at(gone).touches);
    CHECK(at(899).touches > at(back).touches);
    const ContactLog& log = play.log();
    CHECK(count(log, [&](const Record& r) { // and nothing it touched is still touched
              return (log.name(r.entity) == "ash" || log.name(r.other) == "ash") && r.begin <= static_cast<double>(gone) / 60.0 && r.end > static_cast<double>(gone) / 60.0 + 1e-9;
          }) == 0);
    for (const long long f : {gone - 1, gone, gone + 40, back - 1, back, back + 1, back + 9, back + 200}) {
        Stage sought(doc);
        sought.seekTo(f);
        const Look now = look(sought);
        INFO("frame " << f << "; gone from " << gone << ", back at " << back);
        CHECK(now.shown == at(f).shown);
        CHECK(now.presses == at(f).presses);
        CHECK(now.touches == at(f).touches);
        if (now.shown) {
            CHECK(now.palette == at(f).palette);
        }
        if (f == back) { // it was nowhere the frame before, so it does not streak in from its last pose
            CHECK(at(f).before == at(f).palette);
            CHECK(now.before == now.palette);
        }
    }
}

TEST_CASE("a moving thing has one shape, wherever it is when somebody first asks", "[contact][seek][determinism][adr3231]") {
    json doc = clearing();
    doc["nodes"].push_back({{"name", "crate"},
                            {"kind", "procedural"},
                            {"position", {4.0, 0.5, 4.0}},
                            {"rotation", {0.0, 30.0, 0.0}},
                            {"procedural", {{"source", {{"kind", "box"}, {"size", {2.0, 1.0, 0.6}}}}, {"distribution", {{"kind", "single"}}}}}});
    json mind = test::contacts::mind("crate", 7u);
    mind.erase("clips");
    doc["entities"].push_back(mind);
    const auto crate = [](const Stage& s) {
        const auto& bodies = s.comp->contacts()->bodies();
        const auto it = std::find_if(bodies.begin(), bodies.end(), [](const contact::Body& b) { return b.name == "crate"; });
        REQUIRE(it != bodies.end());
        return *it;
    };
    Stage early(doc);
    Stage late(doc);
    early.playThrough(600);
    late.comp->setContactRecording(false);
    late.comp->setContactResponses(false);
    late.playThrough(400); // it has gone somewhere and turned
    late.comp->setContactRecording(true);
    late.seekTo(600);
    CHECK(crate(early).lo == crate(late).lo);
    CHECK(crate(early).hi == crate(late).hi);
    CHECK(crate(early).hi.x - crate(early).lo.x == Catch::Approx(2.0f).margin(1e-3));
    CHECK(crate(early).hi.z - crate(early).lo.z == Catch::Approx(0.6f).margin(1e-3));
    INFO(firstDifference(early.log(), late.log()));
    CHECK(early.log() == late.log());
}

TEST_CASE("the first frame can still finish building the scene", "[contact][determinism][adr3231]") {
    // A render seeks to its start before its first frame, and what drives the scene's shape is applied in that frame.
    Stage render(clearing());
    Stage play(clearing());
    const auto widen = [](Stage& s) {
        params::IParameter* const count = s.params.find("procedural/field/distribution/gridCountX");
        REQUIRE(count != nullptr);
        count->setBaseComponent(0, 20.0f);
    };
    render.comp->seekWithDirector(0.0, render.params, entity::SeekBudget{.rate = 60.0}, 1.0 / 60.0);
    widen(render);
    widen(play);
    render.playThrough(300);
    play.playThrough(300);
    CHECK(render.comp->contacts()->plants().size() == 20 * 16 + 2);
    CHECK(render.comp->contacts()->plants().size() == play.comp->contacts()->plants().size());
    INFO(firstDifference(play.log(), render.log()));
    CHECK(play.log() == render.log());
}

// Everything the picture of a frame is made from that contacts could reach.
std::string firstPictureDifference(const Stage& a, const Stage& b) {
    for (const params::IParameter* p : a.params.ordered()) {
        const params::IParameter* q = b.params.find(p->path());
        for (std::size_t c = 0; q != nullptr && c < p->componentCount(); ++c) {
            if (p->finalComponent(c) != q->finalComponent(c) || p->baseComponent(c) != q->baseComponent(c)) {
                return "parameter " + p->path();
            }
        }
    }
    const scene::Scene& x = a.comp->scene();
    const scene::Scene& y = b.comp->scene();
    for (std::size_t r = 0; r < x.rigs.size(); ++r) {
        if (x.rigs[r].palette != y.rigs[r].palette) {
            return "pose of " + x.rigs[r].name;
        }
    }
    for (std::size_t e = 0; e < x.entities.size(); ++e) {
        if (x.entities[e].transform.matrix() != y.entities[e].transform.matrix() || x.entities[e].visible != y.entities[e].visible) {
            return "place of " + x.entities[e].name;
        }
    }
    const auto& minds = a.comp->entityWorld().entities();
    for (std::size_t e = 0; e < minds.size(); ++e) {
        const entity::Entity& other = *b.comp->entityWorld().entities()[e];
        if (minds[e]->state().position() != other.state().position() || minds[e]->state().speed != other.state().speed) {
            return "body " + minds[e]->name();
        }
    }
    return {};
}

TEST_CASE("recording what touches what changes nothing that is drawn", "[contact][seek][determinism][adr3231]") {
    for (const bool directed : {false, true}) {
        for (const bool terrain : {false, true}) {
            json doc = clearing(terrain);
            for (json& n : doc["nodes"]) {
                if (terrain && n["name"] == "birch") { // feet put on the ground, which measuring poses for
                    n["animation"]["contacts"] = {"mixamorig:LeftFoot", "mixamorig:RightFoot"};
                    for (const std::string side : {"Left", "Right"}) {
                        n["animation"]["layers"].push_back({{"name", side}, {"kind", "foot"}, {"drive", "ground"}, {"chain", {"mixamorig:" + side + "UpLeg", "mixamorig:" + side + "Leg", "mixamorig:" + side + "Foot"}}});
                    }
                }
            }
            if (directed) {
                doc["staging"] = {{"actors", {{{"name", "ghost"}, {"body", "ash"}}}},
                                  {"scenarios", {{{"name", "vanish"}, {"actor", "ghost"}, {"autoStart", true}, {"maxCycles", 2},
                                                  {"beats", {{{"name", "go"},
                                                              {"cues", {{{"role", "actor"},
                                                                         {"steps", {{{"kind", "wait"}, {"name", "a"}, {"duration", 2.0}},
                                                                                    {{"kind", "hide"}, {"name", "b"}},
                                                                                    {{"kind", "wait"}, {"name", "c"}, {"duration", 2.0}},
                                                                                    {{"kind", "show"}, {"name", "d"}}}}}}}}}}}}}};
            }
            Stage off(doc);
            Stage on(doc);
            Stage measuring(doc);
            off.comp->setContactRecording(false);
            off.comp->setContactResponses(false);
            measuring.comp->setContactMeasuring(true);
            bool hidden = false;
            const auto same = [&](const char* when) {
                INFO(when << (directed ? ", directed" : "") << (terrain ? ", terrain" : ", imported ground") << ", frame " << off.frame);
                CHECK(firstPictureDifference(off, on) == "");
                CHECK(firstPictureDifference(off, measuring) == "");
                hidden = hidden || off.params.find("nodes/ash/visible")->finalComponent(0) < 0.5f;
            };
            while (off.frame < 330) {
                off.tick();
                on.tick();
                measuring.tick();
                if (off.frame % 15 == 0) {
                    same("played");
                }
            }
            for (const long long to : {500LL, 170LL, 171LL, 0LL, 420LL}) {
                for (Stage* s : {&off, &on, &measuring}) {
                    s->comp->seekWithDirector(static_cast<double>(to) / 60.0, s->params, entity::SeekBudget{.rate = 60.0}, 1.0 / 60.0);
                    s->frame = to;
                }
                same("as a seek left it");
                for (Stage* s : {&off, &on, &measuring}) {
                    s->tick(true);
                }
                same("the frame a seek lands on");
                for (Stage* s : {&off, &on, &measuring}) {
                    s->playThrough(to + 20);
                }
                same("played on");
            }
            CHECK(hidden == directed);
            CHECK(on.log().records().size() > 20);
        }
    }
}

TEST_CASE("a paused playhead touches nothing twice", "[contact][determinism][adr3231]") {
    Stage through(clearing());
    Stage paused(clearing());
    for (long long f = 30; f <= 300; f += 30) {
        through.playThrough(f);
        paused.playThrough(f);
        for (int i = 0; i < 3; ++i) {
            --paused.frame;
            paused.tick(true);
        }
    }
    INFO(firstDifference(through.log(), paused.log()));
    CHECK(through.log() == paused.log());
}

TEST_CASE("a footfall says which foot, on what, and when between two frames", "[contact][adr3231][adr3232]") {
    Stage stage(clearing());
    stage.playThrough(60 * 14);
    const ContactLog& log = stage.log();
    std::set<std::string> parts;
    std::set<std::string> surfaces;
    std::set<std::string> plants;
    bool between = false;
    for (std::size_t i = 0; i < log.records().size(); ++i) {
        const Record& r = log.records()[i];
        INFO(log.idOf(r) << " with " << log.name(r.other) << " (" << log.name(r.surface) << ") at " << r.begin);
        if (r.kind == Kind::Foot) {
            parts.insert(log.name(r.part));
            surfaces.insert(log.name(r.surface));
            CHECK(r.state == State::Touched);
            CHECK(log.name(r.other).starts_with("clearing"));
            CHECK(log.name(r.surface) == (r.point.x < 0.0f ? "moss" : "snow")); // the deck four metres up is not ground
            CHECK(std::abs(r.point.y) < 1e-4f);
            CHECK(r.normal.y > 0.99f);
            between = between || std::abs(r.begin * 60.0 - std::round(r.begin * 60.0)) > 0.05;
        }
        if (r.with == With::Plant) {
            plants.insert(log.name(r.other));
        }
        CHECK(r.intensity >= 0.0f);
        CHECK(r.intensity <= 1.0f);
    }
    CHECK(parts == std::set<std::string>{"left_foot", "right_foot"});
    CHECK(surfaces == std::set<std::string>{"moss", "snow"});
    CHECK(between);
    CHECK(plants.contains("field"));
    CHECK(stage.comp->contacts()->plants().size() == 16 * 16 + 2); // and the bush, and the fern in the ground's file
}

TEST_CASE("ground is the first surface below, whatever is above or under it", "[contact][adr3232]") {
    const auto box = [](glm::vec3 lo, glm::vec3 hi) {
        auto made = scene::makeSourceMesh({.kind = scene::PrimitiveKind::Box, .size = hi - lo});
        REQUIRE(made.has_value());
        for (scene::Vertex& v : made->vertices) {
            v.position += 0.5f * (lo + hi);
        }
        return std::make_shared<const scene::MeshData>(std::move(*made));
    };
    contact::SolidMeshes solids;
    const auto add = [&](const char* name, glm::vec3 lo, glm::vec3 hi, const glm::mat4& at = glm::mat4(1.0f)) {
        const auto mesh = box(lo, hi);
        solids.addPiece(solids.addMesh([mesh] { return mesh; }, lo, hi), at, {name, name, -1, false});
    };
    add("floor", {-10, -1, -10}, {10, 0, 10});
    add("bridge", {-2, 2, -10}, {2, 2.25f, 10});
    add("far rock", {100, 0, 100}, {101, 5, 101});
    glm::mat4 ramp(1.0f);
    ramp[1][0] = 0.0f;
    ramp = glm::mat4(glm::vec4(2, 1, 0, 0), glm::vec4(-0.5f, 1, 0, 0), glm::vec4(0, 0, 2, 0), glm::vec4(6, 0, 0, 1));
    add("ramp", {-1, -0.5f, -1}, {1, 0, 1}, ramp);
    solids.build();
    const auto under = [&](glm::vec3 p, float reach = 3.0f) {
        const contact::GroundHit hit = solids.below(p, reach);
        return hit.found ? solids.piece(hit.piece).node + "@" + std::to_string(static_cast<int>(std::lround(hit.point.y * 100.0f)))
                         : std::string("nothing");
    };
    CHECK(under({0, 0.5f, 0}) == "floor@0");    // walking under the bridge
    CHECK(under({0, 2.6f, 0}) == "bridge@225"); // walking over it
    CHECK(under({0, 2.1f, 0}) == "bridge@200"); // a foot sunk into the deck is not on the floor two metres down
    CHECK(under({5, 0.5f, 5}) == "floor@0");
    CHECK(under({5, 9.0f, 5}) == "nothing"); // out of reach
    CHECK(under({50, 1, 50}) == "nothing");
    CHECK(under({6.0f, 0.4f, 0.0f}) == "ramp@0");
    CHECK(solids.below({6.0f, 0.4f, 0.0f}, 3.0f).normal.y < 0.95f);
    CHECK(solids.below({6.0f, 0.4f, 0.0f}, 3.0f).normal.y > 0.8f);
    CHECK(solids.indexed() == 3); // the far rock was never looked at
}

TEST_CASE("a craft lands once, between two frames, and leaves", "[contact][adr3231]") {
    contact::Recorder recorder;
    contact::Body craft;
    craft.name = "craft";
    craft.lo = {-3.0f, 0.0f, -3.0f};
    craft.hi = {3.0f, 2.0f, 3.0f};
    contact::PlantField plants;
    const std::uint32_t grass = plants.addKind({"grass", "grass"});
    plants.add({{1.0f, 0.0f, 0.0f}, 0.2f, 0.4f, 0.2f, grass, 0});
    plants.add({{9.0f, 0.0f, 0.0f}, 0.2f, 0.4f, 0.2f, grass, 1});
    plants.build();
    recorder.configure({craft}, std::move(plants), {});
    const contact::GroundFn flat = [](const glm::vec3& from, float reach) {
        contact::Ground g;
        g.found = from.y >= 0.0f && from.y <= reach;
        g.point = {from.x, 0.0f, from.z};
        g.node = "land";
        g.surface = "ground";
        return g;
    };
    const auto height = [](double t) { return static_cast<float>(t < 4.0 ? 3.7 - t : t < 6.0 ? 0.0 : t - 6.0); };
    std::vector<contact::Recorder::Snapshot> kept;
    std::vector<ContactLog> played;
    for (int f = 0; f <= 480; ++f) {
        const double t = f / 60.0;
        contact::BodyStep step;
        step.world[3] = glm::vec4(0.0f, std::max(height(t), 0.0f), 0.0f, 1.0f);
        recorder.step(t, std::span(&step, 1), flat);
        kept.push_back(recorder.snapshot());
        played.push_back(recorder.log());
    }
    const ContactLog& log = recorder.log();
    std::vector<Record> landings;
    std::vector<Record> brushed;
    for (std::size_t i = 0; i < log.records().size(); ++i) {
        (log.records()[i].with == With::Plant ? brushed : landings).push_back(log.records()[i]);
    }
    REQUIRE(landings.size() == 1);
    CHECK(landings[0].kind == Kind::Landing);
    CHECK(landings[0].begin == Catch::Approx(3.64).margin(1e-3)); // six centimetres up is down, for a craft this size
    CHECK(landings[0].speed == Catch::Approx(1.0).margin(1e-2));
    CHECK_FALSE(landings[0].open());
    CHECK(landings[0].end > 6.0);
    REQUIRE(brushed.size() == 1); // the grass it came down on, and not the grass nine metres away
    CHECK(brushed[0].instance == 0);
    // A snapshot is what the log was, however much has been written since.
    for (std::size_t f = 0; f < kept.size(); f += 37) {
        recorder.restore(kept[f]);
        CHECK(recorder.log() == played[f]);
    }
}

TEST_CASE("an edit of the ground or the plants keeps the log, but for what it changed", "[contact][adr3251]") {
    // A sledge slides along x over a floor, then a mat, brushing grass. It stops on the mat, in the last of it.
    const auto box = [](const char* name, float height = 1.0f) {
        contact::Body b;
        b.name = name;
        b.lo = {-0.4f, 0.0f, -0.4f};
        b.hi = {0.4f, height, 0.4f};
        return b;
    };
    struct World {
        float mat = 0.0f;     // how far along z it lies
        int before = 0;       // plants that come first in the list
        bool regrown = false; // the grass stands in another order
    };
    const auto mesh = std::make_shared<scene::MeshData>();
    const auto plants = [](const World& w) {
        contact::PlantField out;
        const std::uint32_t weed = out.addKind({"weed", "weed"});
        for (int i = 0; i < w.before; ++i) {
            out.add({{50.0f + static_cast<float>(i), 0.0f, 0.0f}, 0.2f, 0.4f, 0.2f, weed, i});
        }
        const std::uint32_t grass = out.addKind({"grass", "grass"});
        for (int i = 0; i < 3; ++i) {
            out.add({{1.0f + 2.0f * static_cast<float>(w.regrown ? 2 - i : i), 0.0f, 0.0f}, 0.1f, 0.4f, 0.1f, grass, i});
        }
        out.build();
        return out;
    };
    const auto solids = [&](const World& w) {
        contact::SolidMeshes out;
        const std::uint32_t slab = out.addMesh([mesh] { return mesh; }, {-1.0f, 0.0f, -1.0f}, {1.0f, 0.0f, 1.0f}, 7);
        glm::mat4 at(1.0f);
        out.addPiece(slab, at, {"floor", "planks", -1, false});
        at[3] = glm::vec4(4.0f, 0.0f, w.mat, 1.0f);
        out.addPiece(slab, at, {"mat", "wool", -1, false});
        out.build();
        return out;
    };
    const contact::GroundFn ground = [](const glm::vec3& from, float reach) {
        contact::Ground g;
        g.found = from.y >= 0.0f && from.y <= reach;
        g.point = {from.x, 0.0f, from.z};
        g.node = from.x < 3.0f ? "floor" : "mat";
        return g;
    };
    contact::Recorder recorder;
    const auto play = [&](int from, int to) {
        for (int f = from; f <= to; ++f) {
            const double t = f / 60.0;
            std::array<contact::BodyStep, 2> steps;
            // Down on the floor, up, along, and down on the mat.
            const float up = t < 0.5 ? 0.0f : t < 4.5 ? 0.2f : 0.0f;
            steps[0].world[3] = glm::vec4(std::clamp(static_cast<float>(t) - 0.5f, 0.0f, 4.5f), up, 0.0f, 1.0f);
            steps[1].world[3] = glm::vec4(0.0f, 0.0f, 30.0f, 1.0f);
            recorder.step(t, steps, ground);
        }
    };
    const auto count = [&](std::string_view name) {
        int n = 0;
        for (std::size_t i = 0; i < recorder.log().records().size(); ++i) {
            n += recorder.log().name(recorder.log().records()[i].other) == name ? 1 : 0;
        }
        return n;
    };
    const World first;
    const std::vector<contact::Body> cast{box("sledge"), box("crate")};
    recorder.configure(cast, plants(first), solids(first));
    play(0, 330); // it stands still from 5 s on
    const int onFloor = count("floor"), onMat = count("mat"), inGrass = count("grass");
    REQUIRE(onFloor > 0);
    REQUIRE(onMat > 0);
    REQUIRE(inGrass == 3);
    const ContactLog log = recorder.log();
    const std::uint64_t generation = recorder.generation();
    const std::size_t went = log.path().size();

    SECTION("nothing it touched has changed") {
        recorder.configure(cast, plants({.before = 5}), solids(first));
        CHECK(recorder.log() == log);
        CHECK(recorder.generation() == generation);
        // The grass it stands in has another number in the list now, and is the same grass.
        play(331, 340);
        CHECK(count("grass") == 3);
        CHECK(count("weed") == 0);
    }
    SECTION("the mat was moved") {
        recorder.configure(cast, plants(first), solids({.mat = 0.5f}));
        CHECK(count("floor") == onFloor);
        CHECK(count("mat") == 0);
        CHECK(count("grass") == 3);
        CHECK(recorder.log().path().size() == went);
        CHECK(recorder.generation() != generation);
        play(331, 332); // it has not moved, and rests on what is there now
        CHECK(count("mat") == 1);
    }
    SECTION("the grass was numbered afresh") {
        recorder.configure(cast, plants({.regrown = true}), solids(first));
        CHECK(count("grass") == 0); // rather than name the wrong ones
        CHECK(count("mat") == onMat);
    }
    SECTION("another walker, as many as before") {
        recorder.configure({box("sledge"), box("barrel")}, plants(first), solids(first));
        CHECK(recorder.log().records().empty());
        CHECK_FALSE(recorder.begun());
    }
    SECTION("the same name, another shape") {
        recorder.configure({box("sledge", 2.0f), box("crate")}, plants(first), solids(first));
        CHECK_FALSE(recorder.begun());
    }
    SECTION("a crowd of another size") {
        contact::Among among;
        among.others = 1;
        recorder.configure(cast, plants(first), solids(first), {}, among);
        CHECK_FALSE(recorder.begun());
    }
}

bool samePresses(const std::vector<contact::Press>& a, const std::vector<contact::Press>& b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const contact::Press& p, const contact::Press& q) {
        return p.at == q.at && p.along == q.along && p.radius == q.radius && p.amount == q.amount;
    });
}

TEST_CASE("a scene with plants and people presses the plants, the same however a frame is reached",
          "[contact][press][seek][determinism][adr3235]") {
    for (const bool terrain : {false, true}) {
        INFO((terrain ? "terrain" : "imported ground"));
        const json doc = clearing(terrain);
        const auto fresh = [&] {
            auto s = std::make_unique<Stage>(doc);
            s->comp->setContactRecording(false); // nobody asks: the plants are reason enough
            return s;
        };
        auto play = fresh();
        std::vector<scene::Scene::Presses> frames;
        while (play->frame <= 420) {
            play->tick();
            frames.push_back(play->comp->scene().presses);
        }
        REQUIRE(play->comp->contacts() != nullptr);
        CHECK(std::count_if(frames.begin(), frames.end(), [](const auto& p) { return p.now.size() > 3; }) > 60);

        // Scrubs, forwards and back.
        auto scrub = fresh();
        for (const long long to : {150LL, 400LL, 90LL, 91LL, 333LL, 0LL, 420LL}) {
            scrub->comp->seekWithDirector(static_cast<double>(to) / 60.0, scrub->params, entity::SeekBudget{.rate = 60.0}, 1.0 / 60.0);
            scrub->frame = to;
            scrub->tick(/*landing=*/true);
            INFO("frame " << to << ": " << scrub->comp->scene().presses.now.size() << " and " << frames[static_cast<std::size_t>(to)].now.size());
            CHECK(samePresses(scrub->comp->scene().presses.now, frames[static_cast<std::size_t>(to)].now));
            CHECK(samePresses(scrub->comp->scene().presses.before, scrub->comp->scene().presses.now)); // a landing has no motion
        }
        // A render of a part: seek, then on.
        auto part = fresh();
        part->comp->seekWithDirector(4.0, part->params, entity::SeekBudget{.rate = 60.0}, 1.0 / 60.0);
        part->frame = 240;
        part->tick(true);
        while (part->frame <= 420) {
            const auto f = static_cast<std::size_t>(part->frame);
            part->tick();
            INFO("frame " << f);
            CHECK(samePresses(part->comp->scene().presses.now, frames[f].now));
            CHECK(samePresses(part->comp->scene().presses.before, frames[f].before));
        }
    }
}

TEST_CASE("imported plants lean from their own roots, alone, in another file or in a field", "[contact][press][adr3235]") {
    Stage stage(clearing());
    stage.tick();
    const scene::Scene& scene = stage.comp->scene();
    std::map<std::string, scene::Entity::Press> leaning;
    for (const scene::Entity& e : scene.entities) {
        if (e.press.give > 0.0f) {
            leaning[e.name] = e.press;
        }
    }
    INFO(leaning.size());
    REQUIRE(leaning.size() == 2); // the bush and the fern in the ground's own file; not the ground, the deck or the people
    for (const auto& [name, press] : leaning) {
        const auto e = std::find_if(scene.entities.begin(), scene.entities.end(), [&](const auto& x) { return x.name == name; });
        INFO(name);
        CHECK(e->transform.matrix()[3].y + press.rootAbove == Catch::Approx(name.find("Fern") != std::string::npos ? 0.0f : -0.1f).margin(0.02));
        const auto [lo, hi] = scene.meshBounds(e->mesh); // it is asked for where it stands, not at its file's origin (ADR-3259)
        const glm::vec3 a = e->transform.matrix() * glm::vec4(lo, 1.0f);
        const glm::vec3 b = e->transform.matrix() * glm::vec4(hi, 1.0f);
        CHECK(e->transform.matrix()[3].x + press.rootAside.x == Catch::Approx(0.5f * (a.x + b.x)).margin(0.02));
        CHECK(e->transform.matrix()[3].z + press.rootAside.y == Catch::Approx(0.5f * (a.z + b.z)).margin(0.02));
        CHECK(press.halfWidth == Catch::Approx(0.5f * std::max(std::abs(b.x - a.x), std::abs(b.z - a.z))).margin(0.02));
        CHECK(press.height == Catch::Approx(name.find("Fern") != std::string::npos ? 0.7f : 0.486f).margin(0.02));
    }
    REQUIRE(scene.procedurals.size() == 1);
    CHECK(scene.procedurals[0].pressGive == 1.0f);
}

TEST_CASE("a scene where nothing can lean records nothing", "[contact][press][adr3235]") {
    json bare = clearing();
    json still = clearing();
    std::erase_if(bare["nodes"].get_ref<json::array_t&>(),
                  [](const json& n) { return n["name"] == "clearing" || n["name"] == "bush" || n["name"] == "field"; });
    still["entities"] = json::array();
    for (const json& doc : {bare, still}) {
        Stage stage(doc);
        stage.comp->setContactRecording(false);
        stage.playThrough(90);
        CHECK(stage.comp->contacts() == nullptr);
        CHECK_FALSE(stage.comp->scene().presses.any());
    }
}

TEST_CASE("a low camera presses the plants it passes among, and a high one does not", "[contact][press][seek][adr3235]") {
    json doc = clearing();
    doc["entities"] = json::array(); // nobody but the camera
    std::erase_if(doc["nodes"].get_ref<json::array_t&>(),
                  [](const json& n) { return n["name"] == "ash" || n["name"] == "birch" || n["name"] == "cedar"; });
    doc["wind"] = {{"wake", {{"enabled", true}, {"radius", 2.0}}}};
    const auto shoot = [](Stage& s, long long frame, float height, bool landing) {
        scene::Camera camera = s.comp->scene().camera;
        camera.position = {static_cast<float>(frame) / 30.0f, height, 0.3f}; // over the bush at (2, 0, 0) in a second
        camera.target = camera.position + glm::vec3(1.0f, 0.0f, 0.0f);
        s.comp->setCameraOverride(camera);
        s.frame = frame;
        s.tick(landing);
        return s.comp->scene().presses;
    };
    Stage low(doc);
    Stage high(doc);
    low.comp->setContactRecording(false);
    high.comp->setContactRecording(false);
    std::vector<scene::Scene::Presses> frames;
    for (long long f = 0; f <= 90; ++f) {
        frames.push_back(shoot(low, f, 1.0f, false));
        CHECK_FALSE(shoot(high, f, 12.0f, false).any());
    }
    REQUIRE(frames[60].now.size() == 1);
    CHECK(glm::distance(frames[60].now[0].at, glm::vec2(2.0f, 0.3f)) < 1e-5f);
    CHECK(frames[60].now[0].amount > 0.9f);
    CHECK(glm::length(contact::pushAt(frames[60].now, {2.0f, 0.0f})) > 0.5f);
    CHECK(samePresses(frames[60].before, frames[59].now));
    Stage jumped(doc);
    jumped.comp->setContactRecording(false);
    jumped.comp->seekWithDirector(1.0, jumped.params, entity::SeekBudget{.rate = 60.0}, 1.0 / 60.0);
    CHECK(samePresses(shoot(jumped, 60, 1.0f, true).now, frames[60].now));
}

TEST_CASE("what a frame drives does not change what the world is set up from", "[contact][seek][determinism][adr3231]") {
    // The field is turned and swollen as a route or a track would, on every frame a play shows.
    const auto drive = [](Stage& s) {
        for (const char* path : {"nodes/field/position", "nodes/field/scale"}) {
            params::IParameter* p = s.params.find(path);
            REQUIRE(p != nullptr);
            p->setFinalComponent(0, p->baseComponent(0) + 0.4f + 0.01f * static_cast<float>(s.frame % 40));
        }
    };
    const auto playDriven = [&](Stage& s, long long last) {
        while (s.frame <= last) {
            FrameTime time;
            time.renderTime = static_cast<double>(s.frame) / s.fps;
            time.deltaTime = s.frame == 0 ? 0.0 : 1.0 / s.fps;
            time.frameIndex = static_cast<std::uint64_t>(s.frame);
            s.params.resetFinals();
            drive(s);
            s.comp->updateBehaviour(time, s.bus);
            s.comp->update(time);
            ++s.frame;
        }
    };
    Stage plain(clearing());
    plain.playThrough(300);
    Stage driven(clearing());
    playDriven(driven, 300);
    REQUIRE(plain.log().records().size() > 10);
    INFO(firstDifference(plain.log(), driven.log()));
    CHECK(plain.log() == driven.log());
    // And a scrub after such frames goes on from its checkpoints.
    driven.seekTo(280);
    playDriven(driven, 290);
    driven.seekTo(270);
    CHECK(driven.comp->entityWorld().lastSeekWork().restoredFrom > 0.0);
    CHECK(driven.params.find("nodes/field/position")->finalComponent(0) == driven.params.find("nodes/field/position")->baseComponent(0));
}

// One who stands with a foot on a slab the ground's file has: imported ground, no terrain.
json onASlab(float top) {
    static_cast<void>(scratch());
    test::writeTinyGltf(scratch() / ("slab" + std::to_string(static_cast<int>(100.0f * top)) + ".gltf"),
                        {test::tinyQuad("Floor", "Stone", {-10.0f, 0.0f, -10.0f}, {10.0f, 0.0f, 10.0f}),
                         test::tinyBox("Slab", "Stone", {0.0f, -0.1f, -5.0f}, {5.0f, top, 5.0f})}); // under one half of the body
    json doc{{"format", "avgen-scene"}, {"version", 1}, {"name", "slab"}};
    json who = test::contacts::walker("ash", {0.0f, 0.0f, 0.0f});
    who["animation"]["layers"] = json::array();
    for (const char* side : {"Left", "Right"}) {
        const std::string leg = std::string("mixamorig:") + side;
        who["animation"]["layers"].push_back({{"name", side}, {"kind", "foot"}, {"drive", "ground"}, {"footAlign", 0.0},
                                              {"chain", {leg + "UpLeg", leg + "Leg", leg + "Foot"}}});
    }
    doc["nodes"] = {{{"name", "floor"}, {"kind", "gltf"},
                     {"asset", (scratch() / ("slab" + std::to_string(static_cast<int>(100.0f * top)) + ".gltf")).string()}}, who};
    doc["entities"] = json::array({test::contacts::mind("ash", 3)});
    doc["entities"][0]["behaviors"] = json::array(); // stands
    return doc;
}

std::pair<float, float> feetOf(Stage& s) { // left and right, metres above the floor
    const scene::SkinnedRig& rig = s.comp->scene().rigs.front();
    std::vector<glm::mat4> model;
    scene::poseToModel(rig.skeleton, rig.pose, model);
    const auto up = [&](const char* joint) { return 0.02f * model[static_cast<std::size_t>(rig.skeleton.find(joint))][3].y; };
    return {up("mixamorig:LeftFoot"), up("mixamorig:RightFoot")};
}

TEST_CASE("a planted foot stands on the model under it", "[contact][feet][adr3236]") {
    Stage flat(onASlab(0.0f));
    Stage step(onASlab(0.2f));
    flat.comp->setContactRecording(false);
    step.comp->setContactRecording(false);
    flat.playThrough(60);
    step.playThrough(60);
    const auto [flatLeft, flatRight] = feetOf(flat);
    const auto [left, right] = feetOf(step);
    INFO("flat " << flatLeft << ", " << flatRight << "; step " << left << ", " << right);
    const float raised = std::max(left - flatLeft, right - flatRight);
    const float other = std::min(left - flatLeft, right - flatRight);
    CHECK(raised == Catch::Approx(0.2f).margin(0.03));
    CHECK(std::abs(other) < 0.03f);
    // The same however it is reached.
    Stage sought(onASlab(0.2f));
    sought.comp->setContactRecording(false);
    sought.seekTo(60);
    CHECK(std::abs(feetOf(sought).first - left) < 1e-4f);
    CHECK(std::abs(feetOf(sought).second - right) < 1e-4f);
    // Higher than its knee is a wall, not a step.
    Stage wall(onASlab(1.5f));
    wall.comp->setContactRecording(false);
    wall.playThrough(60);
    CHECK(std::abs(feetOf(wall).first - flatLeft) < 0.03f);
    CHECK(std::abs(feetOf(wall).second - flatRight) < 0.03f);
}

TEST_CASE("a performed body whose feet follow the ground stands on models too", "[contact][feet][adr3236][adr3280]") {
    const auto performed = [](float top) {
        json doc = onASlab(top);
        doc["entities"][0]["behaviors"] = json::array({{{"kind", "ground"}}});
        auto s = std::make_unique<Stage>(doc);
        s->comp->setContactRecording(false);
        scene::Composition::Performer p;
        p.entity = "ash";
        p.to = 100.0;
        p.pose = [](double) { return scene::Composition::PerformerPose{}; };
        p.fit = [](double) { return scene::PoseFit{1.0f, 0.0f, 0.0f, 0.0f}; }; // what the cue calls "height"
        s->comp->setPerformers({p});
        return s;
    };
    const auto flat = performed(0.0f);
    const auto step = performed(0.2f);
    flat->playThrough(60);
    step->playThrough(60);
    const auto [flatLeft, flatRight] = feetOf(*flat);
    const auto [left, right] = feetOf(*step);
    INFO("flat " << flatLeft << ", " << flatRight << "; step " << left << ", " << right);
    CHECK(std::max(left - flatLeft, right - flatRight) == Catch::Approx(0.2f).margin(0.03));
    CHECK(std::abs(std::min(left - flatLeft, right - flatRight)) < 0.03f);
    const auto sought = performed(0.2f);
    sought->seekTo(60);
    CHECK(std::abs(feetOf(*sought).first - left) < 1e-4f);
    CHECK(std::abs(feetOf(*sought).second - right) < 1e-4f);
}

namespace {

const scene::CloudBob& isle() {
    static const scene::CloudBob bob{.name = "isle", .amplitude = {0.3f, 1.0f, 0.2f}, .period = 7.0f};
    return bob;
}

json isleClouds() {
    const scene::CloudBob& b = isle();
    return {{"bobs", {{{"name", b.name}, {"amplitude", {b.amplitude.x, b.amplitude.y, b.amplitude.z}}, {"period", b.period}, {"liftMax", 2.0}}}},
            {"lobes", {{{"c", {0, 900, 0}}, {"r", 1}}}}};
}

// All of it on one piece of ground that floats, or on the same ground at rest.
json afloat(json doc, bool floats) {
    doc["clouds"] = isleClouds();
    for (json& node : doc["nodes"]) {
        if (floats && !node.contains("parent")) {
            node["bob"] = "isle";
        }
    }
    return doc;
}

struct Voyage {
    app::Engine engine{app::EngineMode::Offline};
    long long frame = 0;
    // A box on, over and off a deck, both floating as told, the box keyed.
    Voyage(const char* name, bool deckFloats, bool boxFloats, const json& keys) {
        const auto box = [](const char* id, const char* tag, const json& at, const json& size, bool floats) {
            json node{{"name", id}, {"kind", "procedural"}, {"tags", {tag}}, {"position", at},
                      {"procedural", {{"source", {{"kind", "box"}, {"size", size}}}, {"distribution", {{"kind", "single"}}}}}};
            if (floats) {
                node["bob"] = "isle";
            }
            return node;
        };
        json scene{{"format", "avgen-scene"}, {"version", 1}, {"name", name}, {"clouds", isleClouds()}, {"nodes", json::array()}};
        scene["nodes"].push_back(box("deck", "ground", {0, 9.9, 0}, {20, 0.2, 20}, deckFloats));
        scene["nodes"].push_back(box("mover", "solid", keys.front().at("position"), {0.2, 0.2, 0.2}, boxFloats));
        std::ofstream(scratch() / (std::string(name) + ".scene.json")) << scene.dump();
        const json project{{"format", "avgen-project"}, {"version", 4}, {"app", {{"name", name}}},
                           {"assets", {{"scene", {{"kind", "composition"}, {"path", std::string(name) + ".scene.json"}}}}},
                           {"parameters", json::object()},
                           {"sequence", {{"duration", 10}, {"actors", {{{"id", "m"}, {"node", "mover"}, {"keys", keys}}}}}}};
        const fs::path file = scratch() / (std::string(name) + ".json");
        std::ofstream(file) << project.dump();
        engine.setLiveControl(false);
        const auto loaded = engine.loadFile(file);
        INFO((loaded ? std::string{} : loaded.error().message));
        REQUIRE(loaded.has_value());
        engine.composition()->setContactRecording(true);
    }
    void tick(bool landing = false) {
        FrameTime t;
        t.renderTime = static_cast<double>(frame) / 60.0;
        t.deltaTime = frame == 0 || landing ? 0.0 : 1.0 / 60.0;
        t.frameIndex = static_cast<std::uint64_t>(frame);
        engine.update(t);
        ++frame;
    }
    void playTo(long long last) {
        while (frame <= last) {
            tick();
        }
    }
    void seekTo(long long target) {
        engine.seekSeconds(static_cast<double>(target) / 60.0);
        frame = target;
        tick(true);
    }
    [[nodiscard]] const ContactLog& log() { return engine.composition()->contacts()->log(); }
};

json key(double time, float x, float y) { return {{"time", time}, {"position", {x, y, 0}}, {"interp", "linear"}}; }

} // namespace

TEST_CASE("a surface that floats is met where it is", "[contact][adr3260]") {
    auto made = scene::makeSourceMesh({.kind = scene::PrimitiveKind::Box, .size = {2, 2, 2}});
    REQUIRE(made.has_value());
    const auto mesh = std::make_shared<const scene::MeshData>(std::move(*made));
    contact::SolidMeshes solids;
    const std::uint32_t id = solids.addMesh([mesh] { return mesh; }, {-1, -1, -1}, {1, 1, 1});
    solids.addPiece(id, glm::mat4(1.0f), {"raft", "wood", -1, false, {.drift = 1, .reach = {3, 3, 3}, .way = 1}});
    solids.addPiece(id, glm::translate(glm::mat4(1.0f), {0, -5, 0}), {"rock", "rock"});
    solids.build();
    const auto under = [&](glm::vec3 p) {
        const contact::GroundHit hit = solids.below(p, 20.0f);
        return hit.found ? solids.piece(hit.piece).node + "@" + std::to_string(std::lround(hit.point.y * 100.0f)) : std::string("nothing");
    };
    CHECK(under({0, 4, 0}) == "raft@100");
    solids.floatTo({{0, 2, 0}});
    CHECK(under({0, 4, 0}) == "raft@300");
    CHECK(solids.along({0, 4, 0}, {0, 2.5f, 0}).found);
    CHECK_FALSE(solids.clearOf({0, 3.05f, 0}, 0.1f));
    CHECK(solids.clearOf({0, -1.05f, 0}, 0.1f)); // where its bottom is at rest
    solids.floatTo({{3, 0, 0}});
    CHECK(under({0, 4, 0}) == "rock@-400");
    CHECK(under({3.5f, 4, 0}) == "raft@100");
}

TEST_CASE("what floats together touches as it does at rest", "[contact][seek][determinism][adr3260]") {
    Stage rest(afloat(clearing(), false));
    Stage play(afloat(clearing(), true));
    Stage seek(afloat(clearing(), true));
    rest.playThrough(600);
    seek.playThrough(5);
    for (const long long to : {200, 420, 600}) {
        play.playThrough(to);
        seek.seekTo(to);
        INFO(to << ": " << firstDifference(play.log(), seek.log()));
        CHECK(play.log() == seek.log());
    }
    INFO("at rest and afloat: " << firstDifference(rest.log(), play.log()));
    REQUIRE(count(rest.log(), [](const Record& r) { return r.kind == Kind::Foot && r.state == State::Touched; }) > 20);
    REQUIRE(count(rest.log(), [](const Record& r) { return r.with == With::Plant; }) > 5);
    REQUIRE(rest.log().records().size() == play.log().records().size());
    std::size_t differ = 0;
    for (std::size_t i = 0; i < rest.log().records().size(); ++i) {
        const Record& a = rest.log().records()[i];
        const Record& b = play.log().records()[i];
        const glm::vec3 where = b.point - scene::cloudBobOffset(isle(), b.begin);
        const bool same = rest.log().idOf(a) == play.log().idOf(b) && rest.log().name(a.other) == play.log().name(b.other) && a.instance == b.instance &&
                          a.state == b.state && std::abs(a.begin - b.begin) < 0.002 && glm::length(where - a.point) < 0.01f &&
                          std::abs(a.speed - b.speed) < 0.02f;
        if (!same && differ++ == 0) {
            UNSCOPED_INFO("first at " << i << ": " << rest.log().idOf(a) << " at " << a.begin << " and " << b.begin << ", " << glm::length(where - a.point)
                                      << " m apart, " << a.speed << " and " << b.speed << " m/s");
        }
    }
    CHECK(differ == 0);
}

TEST_CASE("a thing keyed along a deck that floats has the same contacts played and after a jump", "[contact][seek][determinism][adr3260]") {
    const json keys{key(0, -6, 10.1f), key(3, -2, 10.1f), key(4, -2, 11.1f), key(5, 0, 10.1f), key(9, 5, 10.1f)};
    Voyage rest("resting", false, false, keys);
    Voyage play("afloat", true, true, keys);
    Voyage jump("jumped", true, true, keys);
    rest.playTo(498);
    play.playTo(498);
    jump.tick();
    jump.seekTo(498);
    INFO("played and jumped: " << firstDifference(play.log(), jump.log()));
    CHECK(play.log() == jump.log());
    INFO("at rest and afloat: " << firstDifference(rest.log(), play.log()));
    REQUIRE(rest.log().records().size() == 2);
    REQUIRE(play.log().records().size() == 2);
    for (std::size_t i = 0; i < 2; ++i) {
        CHECK(std::abs(rest.log().records()[i].begin - play.log().records()[i].begin) < 0.002);
        CHECK(play.log().records()[i].speed == Catch::Approx(rest.log().records()[i].speed).margin(0.02));
    }
}

TEST_CASE("ground that floats up to a thing touches it", "[contact][seek][determinism][adr3260]") {
    const json keys{key(0, 0, 10.6f), key(9, 0, 10.6f)}; // its bottom half a metre over the deck at rest
    Voyage play("met", true, false, keys);
    Voyage jump("met_jumped", true, false, keys);
    play.playTo(40); // before the deck has gone through it
    jump.tick();
    jump.seekTo(40);
    INFO(firstDifference(play.log(), jump.log()));
    CHECK(play.log() == jump.log());
    REQUIRE(play.log().records().size() == 1);
    const Record& r = play.log().records()[0];
    CHECK(r.begin == Catch::Approx(7.0 / 12.0).margin(0.02)); // half way up
    CHECK(r.speed == Catch::Approx(0.777f).margin(0.03f));    // as fast as the deck comes up
}

TEST_CASE("a keyed lift carries what is on it, and an edited one is looked at again", "[contact][seek][determinism][adr3260]") {
    const json keys{key(0, 0, 10.1f), key(9, 5, 10.1f)}; // along the deck, which rises away from it and comes back
    const auto lifted = [](Voyage& v, float to) {
        std::string path;
        for (const params::IParameter* p : v.engine.params().ordered()) {
            path = p->path().ends_with("bob/0/lift") ? p->path() : path;
        }
        REQUIRE_FALSE(path.empty());
        params::Track track;
        track.target = path;
        track.keys = {{4.0, params::KeyValue{0.0f}}, {6.0, params::KeyValue{to}}};
        if (params::Track* const had = v.engine.timeline().findTrack(path, -1)) {
            had->keys = track.keys;
        } else {
            v.engine.timeline().addTrack(track);
        }
        REQUIRE(v.engine.timeline().bind(v.engine.params()).has_value());
    };
    Voyage play("lifted", true, true, keys);
    Voyage jump("lifted_jumped", true, true, keys);
    for (const float to : {2.0f, -2.0f}) {
        INFO("to " << to);
        lifted(play, to);
        lifted(jump, to);
        play.frame = 0;
        play.engine.seekSeconds(0.0);
        play.playTo(498);
        jump.seekTo(498);
        INFO(firstDifference(play.log(), jump.log()));
        CHECK(play.log() == jump.log());
        REQUIRE(play.log().path().size() > 2);
        const contact::PathSample& last = play.log().path()[play.log().path().size() - 1];
        CHECK(last.position.y == Catch::Approx(10.0f + to + scene::cloudBobOffset(isle(), last.at).y).margin(0.01f));
        CHECK(std::abs(last.above) < 0.01f);
    }
}

TEST_CASE("a mark goes with the ground it was made on", "[contact][seek][determinism][adr3260]") {
    json doc = afloat(clearing(), true);
    doc["contacts"] = json::parse(R"json({"rules": [{"name": "prints", "when": {"kind": "foot", "with": "ground"}, "do": [{"mark": {"depth": 0.05}}, {"glow": {"fade": 3}}]},
                                                    {"name": "trail", "do": [{"mark": {"shape": "trail", "depth": 0.02}}]}]})json");
    Stage play(doc);
    Stage seek(doc);
    std::size_t prints = 0;
    float off = 0.0f;
    const auto look = [&](Stage& stage) {
        const float up = scene::cloudBobOffset(isle(), static_cast<double>(stage.frame - 1) / 60.0).y;
        std::vector<glm::vec3> out;
        for (const scene::ContactMark& m : stage.comp->scene().answers.marks) {
            out.push_back(m.at);
            off = std::max(off, std::abs(m.at.y - up));
            ++prints;
        }
        for (const scene::ContactGlow& g : stage.comp->scene().answers.glows) {
            out.push_back(g.at);
            off = std::max(off, std::abs(g.at.y - up));
        }
        return out;
    };
    std::vector<glm::vec3> last;
    while (play.frame <= 480) {
        play.tick();
        last = look(play);
    }
    CHECK(prints > 1000);
    CHECK(off < 0.02f); // the clearing is level
    seek.tick();
    seek.seekTo(480);
    CHECK(look(seek) == last);
}

TEST_CASE("names from other programs become surfaces and parts people would say", "[contact][adr3232]") {
    CHECK(contact::surfaceName("M_Moss.001", "Plane.003", "ground") == "moss");
    CHECK(contact::surfaceName("Mossy Rock", "", "ground") == "rock");
    CHECK(contact::surfaceName("Material.002", "Snow_Field", "ground") == "snow");
    CHECK(contact::surfaceName("M_Lunar_Regolith", "Plane", "ground") == "lunar regolith");
    CHECK(contact::surfaceName("Material", "Plane.001", "ground") == "ground");
    CHECK(contact::surfaceName("", "", "ground") == "ground");
    CHECK(contact::growthFromName("Fern_012") == contact::Growth::Plant);
    CHECK(contact::growthFromName("GrassGround") == contact::Growth::Solid);
    CHECK(contact::growthFromName("Suzanne") == contact::Growth::Unknown);
    CHECK(contact::partName("mixamorig:LeftFoot") == "left_foot");
    CHECK(contact::partName("DEF-foot.R") == "right_foot");
    CHECK(contact::partName("hoof_fl") == "hoof_fl");

    scene::Skeleton rig;
    for (const char* j : {"root", "MCH-foot.L", "shin.L", "foot.L", "toe.L", "shin.R", "foot.R", "toe.R", "foot_ik.R"}) {
        scene::Joint joint;
        joint.name = j;
        joint.parent = static_cast<int>(rig.joints.size()) - 1;
        rig.joints.push_back(joint);
    }
    rig.joints[5].parent = 0;
    CHECK(contact::footJoints(rig) == std::vector<std::string>{"foot.L", "foot.R"});
}

TEST_CASE("what writes contacts knows nothing of what reads them", "[contact][adr3231]") {
    // The rule that keeps this one system: a detector names no consumer, and a consumer calls no detector.
    const fs::path src = fs::path(AVGEN_SOURCE_DIR) / "src";
    const auto text = [](const fs::path& file) {
        std::ostringstream out;
        out << std::ifstream(file).rdbuf();
        return out.str();
    };
    const std::set<std::string> detectors{"recorder.hpp", "recorder.cpp", "feet.hpp", "feet.cpp", "statics.hpp", "statics.cpp",
                                          "planned.hpp", "planned.cpp", "contact_log.hpp", "contact_log.cpp", "flight.hpp", "flight.cpp",
                                          "plant_lean.hpp", "plant_lean.cpp"}; // how a plant bends: arithmetic for both sides
    for (const std::string& name : detectors) {
        std::istringstream lines(text(src / "contact" / name));
        for (std::string line; std::getline(lines, line);) {
            if (line.starts_with("#include \"")) {
                const std::string file = line.substr(10, line.size() - 11);
                INFO(name << " includes " << file);
                const bool own = file.starts_with("contact/") && detectors.contains(file.substr(8));
                CHECK((own || file.starts_with("core/") || file.starts_with("scene/animation") || file.starts_with("scene/skeleton") ||
                       file.starts_with("scene/motion_analysis") || file.starts_with("scene/scene_types") ||
                       file.starts_with("scene/camera_route_mesh")));
            }
        }
    }
    for (const auto& entry : fs::recursive_directory_iterator(src)) {
        if (!entry.is_regular_file() || (entry.path().extension() != ".cpp" && entry.path().extension() != ".hpp")) {
            continue;
        }
        const std::string name = entry.path().filename().string();
        const std::string body = text(entry.path());
        if (entry.path().parent_path().filename() == "contact" || name.starts_with("composition")) {
            continue; // the host: it says what is where, and nothing else
        }
        INFO(entry.path().string());
        CHECK(body.find("contact/recorder.hpp") == std::string::npos);
        CHECK(body.find("contact/feet.hpp") == std::string::npos);
    }
}
