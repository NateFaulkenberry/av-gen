// A hand that takes a thing along (ADR-3254): from the touch to the planned second the thing is where the hand has it, and
// then where the hand left it, whichever way that second was reached.
//
// A made-up body turns from the hips, so its rigid arm swings a hand through half a metre, and its actor walks and turns
// meanwhile. The thing is a box whose face is at the hand at the second of the touch.

#include "api/session.hpp"
#include "app/engine.hpp"
#include "contact/recorder.hpp"
#include "core/time.hpp"
#include "params/limited.hpp"
#include "scene/composition.hpp"
#include "seq/sequence.hpp"
#include "support/carrying.hpp"
#include "app/edit_system.hpp"
#include "ui/edit/gizmo_session.hpp"
#include "ui/gizmo.hpp"
#include "ui/session/operator_session.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/world_edit.hpp"
#include "ui/world_editor.hpp"

#include <catch2/catch_test_macros.hpp>
#include <glm/gtc/quaternion.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <optional>
#include <sstream>

using namespace avgen;
using namespace avgen::testsupport;
using namespace avgen::testsupport::carrying;
using Down = scene::Composition::CarryReport::Down;

namespace {

// The first thing two records of contacts do not agree on, in words.
std::string unlike(const contact::ContactLog& a, const contact::ContactLog& b) {
    std::ostringstream out;
    out << std::setprecision(12) << "records " << a.records().size() << " / " << b.records().size() << ", path " << a.path().size() << " / " << b.path().size() << ", prints "
        << a.prints().size() << " / " << b.prints().size() << '\n';
    const auto record = [&](const contact::ContactLog& l, const contact::Record& r) {
        out << "  " << l.name(r.entity) << '/' << l.name(r.part) << " on " << l.name(r.other) << ' ' << r.begin << " to " << r.end << " gap " << r.gap << " speed " << r.speed << " at "
            << r.point.x << ' ' << r.point.y << ' ' << r.point.z << " dir " << r.direction.x << ' ' << r.direction.z << " size " << r.size << '\n';
    };
    for (std::size_t i = 0; i < std::min(a.records().size(), b.records().size()); ++i) {
        if (!(a.records()[i] == b.records()[i])) {
            out << "record " << i << '\n';
            record(a, a.records()[i]);
            record(b, b.records()[i]);
            break;
        }
    }
    const auto sample = [&](const contact::ContactLog& l, const contact::PathSample& p) {
        out << "  " << l.name(p.entity) << ' ' << p.at << " at " << p.position.x << ' ' << p.position.y << ' ' << p.position.z << " above " << p.above << " dir " << p.direction.x << ' '
            << p.direction.z << " went " << p.went << '\n';
    };
    for (std::size_t i = 0; i < std::min(a.path().size(), b.path().size()); ++i) {
        if (!(a.path()[i] == b.path()[i])) {
            out << "path " << i << '\n';
            sample(a, a.path()[i]);
            sample(b, b.path()[i]);
            break;
        }
    }
    return out.str();
}

bool says(const std::vector<std::string>& notes, const std::string& words) {
    return std::any_of(notes.begin(), notes.end(), [&](const std::string& n) { return n.find(words) != std::string::npos; });
}

} // namespace

TEST_CASE("a carried thing goes with the hand as drawn, and stays where it is let go", "[contact][seq][adr3254]") {
    for (const bool entity : {false, true}) {
        for (const double fps : {60.0, 24.0}) {
            Scene s;
            s.entity = entity;
            Show show(s, fps);
            INFO((entity ? "driven" : "plain") << " at " << fps);
            show.draw(0);
            const scene::Transform authored = show.place();
            std::optional<glm::mat4> held;
            std::optional<scene::Transform> left;
            glm::vec3 before = authored.position;
            float went = 0.0f;
            for (long long f = 1; f <= std::llround(6.0 * fps); ++f) {
                show.draw(f);
                const double now = static_cast<double>(f) / fps;
                const scene::Transform is = show.place();
                INFO("at " << now);
                const float step = glm::length(is.position - before);
                CHECK(step < 2.5f / static_cast<float>(fps)); // nothing jumps, not at either end
                went += step;
                before = is.position;
                if (now < kStart + kTake) {
                    CHECK(same(is, authored));
                } else if (now < kStart + kLet) {
                    const glm::mat4 inHand = glm::inverse(show.drawn(biped::HandR)) * is.matrix();
                    held = held.value_or(inHand);
                    CHECK(apart(*held, inHand) < 1e-4f);
                } else {
                    left = left.value_or(is);
                    CHECK(same(is, *left));
                }
            }
            CHECK(went > 0.8f);
            REQUIRE(show.comp().carryReports().size() == 1);
            CHECK(show.report().carried);
            CHECK(show.report().notes.empty());
            CHECK(show.report().from == kStart + kTake);
            CHECK(show.report().entity == (entity ? "one_body" : "one"));
        }
    }
}

TEST_CASE("a carried thing is in one place at one second, however it was reached", "[contact][seek][determinism][seq][adr3254]") {
    for (const bool entity : {false, true}) {
        for (const double fps : {60.0, 24.0}) {
            Scene s;
            s.entity = entity;
            s.floor = 0.0;
            Show play(s, fps);
            Show seek(s, fps);
            Show part(s, fps);
            part.seekTo(2.4); // a render that starts while it is carried
            std::vector<std::pair<double, scene::Transform>> was;
            for (const double at : {0.0, 1.4, 1.6, 2.0, 2.4, 2.9, 3.05, 3.2, 5.0}) {
                INFO((entity ? "driven" : "plain") << " at " << fps << ", second " << at);
                play.playTo(at);
                was.emplace_back(at, play.place());
                seek.seekTo(at);
                CHECK(same(play.place(), seek.place()));
                if (at > 2.4) {
                    part.playTo(at);
                    CHECK(same(play.place(), part.place()));
                }
            }
            {
                INFO((entity ? "driven" : "plain") << " at " << fps << '\n' << unlike(play.comp().contacts()->log(), seek.comp().contacts()->log()));
                CHECK(play.comp().contacts()->log() == seek.comp().contacts()->log());
            }
            Show past(s, fps);
            past.seekTo(5.0); // straight past it, without having seen it carried
            CHECK(same(past.place(), was.back().second));
            for (auto it = was.rbegin(); it != was.rend(); ++it) { // and back, to before it was picked up
                past.seekTo(it->first);
                INFO("back at " << it->first);
                CHECK(same(past.place(), it->second));
            }
            CHECK(same(was[0].second, was[1].second));
            CHECK_FALSE(same(was[0].second, was.back().second));
            past.seekTo(0.0); // round again
            past.playTo(2.0);
            CHECK(same(past.place(), was[3].second));
        }
    }
}

TEST_CASE("the limit a replay asks for is the one a parameter is set with", "[params][seek][adr3254]") {
    params::ParamDesc<glm::vec3> desc;
    desc.path = "size";
    desc.defaultValue = glm::vec3(1.0f);
    desc.hardMin = glm::vec3(0.001f, -2.0f, 0.5f);
    desc.hardMax = glm::vec3(100.0f, 2.0f, 0.75f);
    params::ParameterSet set;
    params::IParameter& p = set.add(desc);
    for (std::size_t c = 0; c < 3; ++c) {
        for (const float v : {-1000.0f, -2.0f, -0.3f, 0.0f, 0.0005f, 0.6f, 3.0f, 1000.0f}) {
            INFO("component " << c << ", " << v);
            p.setFinalComponent(c, v);
            CHECK(params::limited(p, c, v) == p.finalComponent(c));
            p.setBaseComponent(c, v);
            CHECK(params::limited(p, c, v) == p.baseComponent(c));
        }
    }
}

TEST_CASE("a thing of no size touches nothing, and nothing touches it", "[contact][seek][determinism][seq][adr3231][adr3254]") {
    // It comes down on the floor, where the figure walks by, and lies there; or it hangs from what has the size.
    const auto touches = [](double size, bool above) {
        Scene s;
        s.floor = 0.0;
        s.carry = false;
        const glm::vec3 way = 0.5f * (kStands + kGoes);
        s.nodes = json::array({{{"name", "speck"}, {"kind", "procedural"}, {"tags", {"solid"}}, {"position", {way.x, 5.0, way.z}},
                                {"procedural", {{"source", {{"kind", "box"}, {"size", {0.2, 0.2, 0.2}}}}, {"distribution", {{"kind", "single"}}}}}}});
        if (above) {
            s.nodes.push_back({{"name", "holder"}, {"kind", "group"}, {"scale", {size, size, size}}});
            s.nodes[0]["parent"] = "holder";
        }
        const double top = document(s)["nodes"].back()["position"][1].get<double>() - 0.2;
        json keys = json::array();
        for (const auto& [t, up] : {std::pair{0.0, 0.5}, std::pair{1.0, 0.5}, std::pair{2.0, 0.0}, std::pair{8.0, 0.0}}) {
            json key{{"time", t}, {"position", {way.x, top + up + 0.1 * size, way.z}}, {"interp", "linear"}};
            if (above) {
                key["position"] = {way.x / size, (top + up) / size + 0.1, way.z / size};
            } else {
                key["scale"] = {size, size, size};
            }
            keys.push_back(key);
        }
        s.actors = json::array({{{"id", "S"}, {"node", "speck"}, {"keys", keys}}});
        Show play(s);
        Show seek(s);
        play.playTo(5.0);
        seek.seekTo(5.0);
        const contact::ContactLog& log = play.comp().contacts()->log();
        INFO((above ? "held, " : "itself, ") << size << '\n' << unlike(log, seek.comp().contacts()->log()));
        CHECK(log == seek.comp().contacts()->log());
        std::pair<std::size_t, std::size_t> found; // the floor, the figure
        for (std::size_t i = 0; i < log.records().size(); ++i) {
            const contact::Record& r = log.records()[i];
            const bool ours = log.name(r.entity) == "speck" || log.name(r.other) == "speck";
            found.first += ours && (r.kind == contact::Kind::Landing || r.kind == contact::Kind::Object) ? 1 : 0;
            found.second += ours && r.kind == contact::Kind::Body ? 1 : 0;
        }
        return found;
    };
    const auto whole = touches(1.0, false);
    CHECK(whole.first > 0);
    CHECK(whole.second > 0);
    CHECK(touches(1.0, true).first > 0);
    CHECK(touches(0.0, false) == std::pair<std::size_t, std::size_t>{});   // what a play draws a thousandth of its size
    CHECK(touches(0.001, true) == std::pair<std::size_t, std::size_t>{}); // as small as a thing can be set

    // And no hand takes it.
    Scene s;
    s.box = {{"scale", {0.0, 0.0, 0.0}}};
    Show show(s);
    show.playTo(2.5);
    CHECK_FALSE(show.report().carried);
    CHECK(show.report().why.find("has no size") != std::string::npos);
}

TEST_CASE("where a hand has a thing is written nowhere", "[contact][seq][project][undo][adr3254]") {
    const Scene s;
    Show show(s);
    const fs::path file = fs::temp_directory_path() / "avgen_carrying_saved.json";
    const auto saved = [&] {
        REQUIRE(show.engine.writeProjectCopy(file).has_value());
        std::ifstream in(file, std::ios::binary);
        std::stringstream all;
        all << in.rdbuf();
        return all.str();
    };
    // An undo step, a preset and an autosave are made of these.
    const auto values = [&] {
        std::vector<std::pair<std::string, float>> all;
        for (const params::IParameter* const p : show.engine.params().ordered()) {
            for (std::size_t c = 0; c < p->componentCount(); ++c) {
                all.emplace_back(p->path(), p->baseComponent(c));
                if (p->path().starts_with("nodes/box/")) {
                    all.emplace_back(p->path() + " final", p->finalComponent(c));
                }
            }
        }
        return all;
    };
    show.draw(0);
    const auto authoredValues = values();
    const std::string first = saved();
    const std::string scene = show.comp().toJson().dump();
    CHECK(first.find("\"carry\": true") != std::string::npos);
    const scene::Transform authored = show.place();
    for (const double at : {2.3, 3.0, 5.0}) {
        show.playTo(at);
        INFO("at " << at);
        CHECK_FALSE(same(show.place(), authored));
        CHECK(saved() == first);
        CHECK(values() == authoredValues);
        CHECK(show.comp().toJson().dump() == scene);
        CHECK(same(show.comp().nodeUncarriedWorldTransform(*show.comp().findNode("box")), authored));
    }
    show.seekTo(2.3);
    CHECK(saved() == first);
    fs::remove(file);
    // Moved while it is carried, it is its own place that moves.
    const ui::EditCommand moved = ui::moveNodes(show.engine, std::vector<std::string>{"box"}, glm::vec3(0.0f, 0.004f, 0.0f));
    REQUIRE(moved.params.size() == 1);
    const params::IParameter* const place = show.engine.params().find("nodes/box/position");
    REQUIRE(place != nullptr);
    for (std::size_t c = 0; c < 3; ++c) {
        CHECK(std::abs(place->baseComponent(c) - (authored.position[static_cast<int>(c)] + (c == 1 ? 0.004f : 0.0f))) < 1e-5f);
    }
}

TEST_CASE("everything that asks where a carried thing is has it in the same frame", "[contact][seq][adr3254]") {
    Scene s;
    s.nodes = json::array({{{"name", "flag"}, {"kind", "procedural"}, {"parent", "box"}, {"position", {0.0, 0.3, 0.05}},
                            {"procedural", {{"source", {{"kind", "box"}, {"size", {0.05, 0.4, 0.05}}}}, {"distribution", {{"kind", "single"}}}}}},
                           {{"name", "guest"}, {"kind", "gltf"}, {"parent", "box"}, {"asset", figure().string()}, {"position", {0.1, 0.0, 0.0}}, {"scale", {0.1, 0.1, 0.1}}}});
    s.lights = json::array({{{"name", "lamp"}, {"type", "point"}, {"node", "box"}, {"position", {0.0, 0.2, 0.0}}, {"intensity", 5.0}, {"range", 4.0}}});
    Show show(s);
    std::vector<glm::vec3> was;
    for (long long f = 0; f <= 300; ++f) {
        show.draw(f);
        was.push_back(show.place().position);
        if (f % 7 != 0) {
            continue;
        }
        INFO("frame " << f);
        const glm::mat4 box = show.place().matrix();
        const auto on = [&](const glm::vec3& at) { return glm::vec3(box * glm::vec4(at, 1.0f)); };
        CHECK(glm::length(show.place("flag").position - on({0.0f, 0.3f, 0.05f})) < 1e-5f);
        CHECK(glm::length(show.place("guest").position - on({0.1f, 0.0f, 0.0f})) < 1e-5f);
        const auto lamp = std::find_if(show.comp().scene().lights.begin(), show.comp().scene().lights.end(), [](const scene::PunctualLight& l) { return l.name == "lamp"; });
        REQUIRE(lamp != show.comp().scene().lights.end());
        CHECK(glm::length(lamp->position - on({0.0f, 0.2f, 0.0f})) < 1e-5f);
        // What the renderer is given, shadows included: they draw the same list.
        int found = 0;
        for (const scene::ProceduralGeometry& g : show.comp().scene().procedurals) {
            const glm::mat4 is = g.distributionTransform.matrix();
            found += apart(is, box) < 1e-5f || apart(is, show.place("flag").matrix()) < 1e-5f ? 1 : 0;
        }
        CHECK(found == 2);
        const scene::WorldBounds bounds = show.comp().nodeBounds("box"); // the outline and the pick
        REQUIRE(bounds.valid);
        CHECK(glm::length(bounds.centre() - glm::vec3(box[3])) < 0.4f); // the flag on it counts
    }
    CHECK(glm::length(was.back() - was.front()) > 0.5f); // or all of it was said of a thing that stood still
    // What bends plants and leaves trails: where the contacts had it.
    const contact::ContactLog& log = show.comp().contacts()->log();
    std::size_t samples = 0;
    for (std::size_t i = 0; i < log.path().size(); ++i) {
        const contact::PathSample& p = log.path()[i];
        if (log.name(p.entity) != "box" || p.at < kStart + kTake) {
            continue;
        }
        ++samples;
        const glm::vec3 at = was[static_cast<std::size_t>(std::clamp(std::llround(p.at * 60.0), 0LL, 300LL))];
        INFO("path at " << p.at);
        CHECK(glm::length(glm::vec2(p.position.x - at.x, p.position.z - at.z)) < 0.1f);
    }
    CHECK(samples >= 2);
}

TEST_CASE("a hand that did not reach a thing takes nothing, and says by how much", "[contact][seq][adr3254]") {
    Scene s;
    s.past = 0.05;
    Show show(s);
    show.draw(0);
    const scene::Transform authored = show.place();
    show.playTo(4.0);
    CHECK(same(show.place(), authored));
    CHECK_FALSE(show.report().carried);
    CHECK(show.report().why.find("5.0 cm") != std::string::npos);
    std::size_t missed = 0;
    for (std::size_t i = 0; i < show.comp().contacts()->log().records().size(); ++i) {
        const contact::Record& r = show.comp().contacts()->log().records()[i];
        missed += r.kind == contact::Kind::Hand && r.reason == contact::Reason::OutOfReach && std::abs(r.gap - 0.05f) < 1e-3f ? 1 : 0;
    }
    CHECK(missed == 1);
}

TEST_CASE("a thing that cannot be carried says why, and stays", "[contact][seq][adr3254]") {
    const auto why = [](const Scene& s, const std::function<void(Show&)>& also = {}) {
        Show show(s);
        if (also) {
            also(show);
        }
        show.playTo(2.5);
        CHECK_FALSE(show.report().carried);
        CHECK(show.report().notes.empty());
        CHECK(same(show.place(), show.comp().nodeUncarriedWorldTransform(*show.comp().findNode("box"))));
        return show.report().why;
    };
    Scene fitted;
    fitted.cue = {{"adjust", "fit"}};
    CHECK(why(fitted).find("adjust final") != std::string::npos);
    Scene nobody;
    nobody.contact = {{"with", {{"node", "nothing"}}}};
    CHECK(why(nobody).find("none of that name") != std::string::npos);
    Scene joint;
    joint.joint = "tail";
    CHECK(why(joint).find("no such joint") != std::string::npos);
    Scene hidden;
    hidden.box = {{"visible", false}};
    CHECK(why(hidden).find("not shown") != std::string::npos);
    CHECK(why(Scene{}, [](Show& show) {
              params::ModRoute route;
              route.source = "audio.rms";
              route.target = "nodes/box/position";
              show.engine.modulator().routes().push_back(route);
          }).find("a signal drives") != std::string::npos);
}

TEST_CASE("nothing is carried by, from or on what floats by itself", "[contact][seq][adr3254]") {
    // So little that the hand is still at the box: what is wrong is not the reach, but that where the thing is taken and
    // left would depend on the second at which it was worked out.
    Scene s;
    s.clouds = {{"lobes", json::array({{{"c", {0.0, 900.0, 0.0}}, {"r", 1.0}}})},
                {"bobs", json::array({{{"name", "isle"}, {"amplitude", {0.0, 0.004, 0.0}}, {"period", 3.0}}})}};
    const json raft{{"name", "raft"}, {"kind", "group"}, {"bob", "isle"}};
    std::string who;
    SECTION("the thing") {
        s.box = {{"bob", "isle"}};
        who = "it floats";
    }
    SECTION("what the thing hangs from") {
        s.nodes = json::array({raft});
        s.box = {{"parent", "raft"}};
        who = "it hangs from raft, which floats";
    }
    SECTION("the character") {
        s.body = {{"bob", "isle"}};
        who = "the character floats";
    }
    SECTION("what the character hangs from") {
        s.nodes = json::array({raft});
        s.body = {{"parent", "raft"}};
        who = "the character hangs from raft, which floats";
    }
    Show show(s);
    show.playTo(4.0);
    INFO(show.report().why);
    CHECK_FALSE(show.report().carried);
    CHECK(show.report().why.find(who) != std::string::npos);
    CHECK(same(show.place(), show.comp().nodeUncarriedWorldTransform(*show.comp().findNode("box"))));
}

TEST_CASE("what is unusual about a carry is said", "[contact][seq][adr3254]") {
    SECTION("the thing has keys of its own") {
        Scene s;
        const json at = document(s)["nodes"].back()["position"];
        json keys = json::array();
        for (const auto& [t, up] : {std::pair{0.0, 0.5}, std::pair{1.4, 0.0}, std::pair{4.0, 0.0}, std::pair{6.0, 2.0}}) {
            keys.push_back({{"time", t}, {"position", {at[0], at[1].get<double>() + up, at[2]}}, {"rotation", {0.0, kFaces, 0.0}}, {"interp", "linear"}});
        }
        s.actors = json::array({{{"id", "B"}, {"node", "box"}, {"keys", keys}}});
        Show show(s);
        show.playTo(4.0);
        const scene::Transform left = show.place();
        CHECK(show.report().carried);
        CHECK(says(show.report().notes, "its own keys move it until 1.51 s"));
        show.playTo(6.0);
        CHECK(same(show.place(), left));
    }
    SECTION("it hangs from something that moves") {
        Scene s;
        s.nodes = json::array({{{"name", "cart"}, {"kind", "group"}}});
        s.box = {{"parent", "cart"}};
        json keys = json::array();
        for (const auto& [t, x] : {std::pair{0.0, 0.0}, std::pair{3.2, 0.0}, std::pair{5.0, 3.0}}) {
            keys.push_back({{"time", t}, {"position", {x, 0.0, 0.0}}, {"interp", "linear"}});
        }
        s.actors = json::array({{{"id", "C"}, {"node", "cart"}, {"keys", keys}}});
        Show show(s);
        show.playTo(3.2);
        const glm::vec3 left = show.place().position;
        CHECK(says(show.report().notes, "it hangs from cart, which moves"));
        show.playTo(5.0);
        CHECK(glm::length(show.place("cart").position) > 2.9f);
        CHECK(glm::length(show.place().position - left) < 1e-4f);
    }
    SECTION("planned past the clip's end") {
        Scene s;
        s.to = 4.0;
        Show show(s);
        show.playTo(5.5);
        CHECK(says(show.report().notes, "the clip ends at 3.51 s"));
        CHECK(show.report().to == kStart + 4.0);
        CHECK(show.report().carried);
    }
    SECTION("a clip that starts over") {
        Scene s;
        s.to = 4.0;
        s.cue = {{"playback", "loop"}};
        Show show(s);
        show.playTo(3.6);
        const scene::Transform left = show.place();
        CHECK(says(show.report().notes, "the clip starts over"));
        CHECK(std::abs(show.report().to - (kStart + kLong)) < 1e-6);
        show.playTo(6.0); // the second time round it is not where the hand is
        REQUIRE(show.comp().carryReports().size() >= 2);
        CHECK_FALSE(show.report(1).carried);
        CHECK(same(show.place(), left));
    }
    SECTION("the next clip begins") {
        Scene s;
        s.then = {{"time", 2.6}, {"clip", "idle"}, {"blend", 0.4}, {"adjust", "final"}};
        Show show(s);
        show.playTo(2.7);
        const scene::Transform left = show.place();
        CHECK(show.report().to == 2.6);
        CHECK(says(show.report().notes, "the next clip begins"));
        show.playTo(4.0);
        CHECK(same(show.place(), left));
    }
    SECTION("the clip is over and something else plays") {
        Scene s;
        s.to = 4.0;
        s.cue = {{"then", "idle"}};
        Show show(s);
        show.playTo(4.0);
        CHECK(says(show.report().notes, "something else plays"));
        CHECK(std::abs(show.report().to - (kStart + kLong)) < 1e-6);
    }
}

TEST_CASE("a thing set down on the ground is a contact, and one left above or in it is measured", "[contact][seq][api][adr3254]") {
    for (const auto& [floor, down] : {std::pair{0.0, Down::Rests}, std::pair{0.25, Down::InTheAir}, std::pair{-0.06, Down::InTheGround}}) {
        Scene s;
        s.floor = floor;
        Show show(s);
        show.playTo(4.0);
        const auto& r = show.report();
        INFO("the ground is " << floor << " under it; measured " << r.below.value_or(-9.0f));
        CHECK(r.carried);
        CHECK(r.down == down);
        REQUIRE(r.below.has_value());
        CHECK(std::abs(static_cast<double>(*r.below) - floor) < 0.002);
        CHECK(r.ground == "floor");
        const contact::ContactLog& log = show.comp().contacts()->log();
        std::size_t landed = 0;
        for (std::size_t i = 0; i < log.records().size(); ++i) {
            const contact::Record& c = log.records()[i];
            landed += log.name(c.entity) == "box" && log.name(c.other) == "floor" && c.begin > kStart + kTake && c.begin <= kStart + kLet + 0.02 ? 1 : 0;
        }
        CHECK((landed == 1) == (floor <= 0.0));

        Show asked(s);
        api::LocalHost host{asked.engine};
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        auto session = api::Session::create(std::move(o), host);
        REQUIRE(session.has_value());
        (*session)->pump();
        const json args{{"entity", "one"}, {"target", "box"}, {"end", 4.0}};
        auto answer = (*session)->call("contact.explain", args);
        REQUIRE(answer.success);
        if (answer.result.value("state", std::string{}) == "scanning") {
            REQUIRE((*session)->call("job.wait", json{{"id", answer.result.at("job")}, {"timeoutMs", 120000}}).success);
            answer = (*session)->call("contact.explain", args);
            REQUIRE(answer.success);
        }
        INFO(answer.result.dump(1));
        CHECK(answer.result.at("answer") == "touched");
        REQUIRE(answer.result.contains("carry"));
        CHECK(answer.result.at("carry").at("carried") == true);
        CHECK(std::abs(answer.result.at("carry").at("letGo").at("gap").get<double>() - floor) < 0.002);
        CHECK(answer.result.at("carry").at("letGo").at("lies") == (floor > 0.0 ? "in the air" : floor < 0.0 ? "in the ground" : "rests"));
    }
}

TEST_CASE("from one hand to another nothing jumps", "[contact][seek][seq][adr3254]") {
    for (const double early : {0.0, 0.3}) { // as the first lets go, and while it still holds on
        const double when = kStart + kLet - early;
        scene::Transform at;
        {
            Show first{Scene{}, 10'000.0}; // so that the second is a frame
            first.engine.setSeekFrameRate(60.0);
            first.seekTo(when);
            at = first.place();
        }
        Scene s; // another figure stands so that its hand is at the box's side then
        const double start = when - kTake;
        const glm::vec3 stands = at.position + at.rotation * glm::vec3(0.0f, 0.0f, 0.1f) - aboutUp(200.0f) * placesOf(turning(kTake))[biped::HandR];
        s.nodes = json::array({{{"name", "two"}, {"kind", "gltf"}, {"asset", figure().string()}, {"position", {stands.x, stands.y, stands.z}}, {"rotation", {0.0, 200.0, 0.0}},
                                {"animation", {{"state", "idle"}, {"blend", 0.1}, {"cullDistance", 0.0}}}}});
        json keys = json::array();
        for (const double t : {0.0, 9.0}) {
            keys.push_back({{"time", t}, {"position", {stands.x, stands.y, stands.z}}, {"rotation", {0.0, 200.0, 0.0}}, {"interp", "linear"}});
        }
        const json takes{{"from", kTake}, {"to", kLet}, {"joint", "hand.r"}, {"with", {{"node", "box"}}}, {"carry", true}};
        const json cue{{"time", start}, {"clip", "take"}, {"blend", 0.1}, {"playback", "once"}, {"adjust", "final"}, {"contacts", json::array({takes})}};
        s.actors = json::array({{{"id", "B"}, {"node", "two"}, {"keys", keys}, {"clips", json::array({cue})}}});
        Show show(s);
        Show seek(s);
        show.draw(0);
        std::optional<glm::mat4> held;
        scene::Transform before = show.place();
        for (long long f = 1; f <= 330; ++f) {
            show.draw(f);
            const double now = static_cast<double>(f) / 60.0;
            const scene::Transform is = show.place();
            INFO("early by " << early << ", at " << now);
            CHECK(glm::length(is.position - before.position) < 0.04f);
            CHECK(std::abs(glm::dot(is.rotation, before.rotation)) > 0.9997f); // under 3 degrees
            before = is;
            if (now >= when && now < when + kLet - kTake) {
                const glm::mat4 inHand = glm::inverse(show.drawn(biped::HandR, "two")) * is.matrix();
                held = held.value_or(inHand);
                CHECK(apart(*held, inHand) < 1e-4f);
            }
        }
        REQUIRE(show.comp().carryReports().size() == 2);
        INFO(show.report(1).why);
        CHECK(show.report(0).carried);
        CHECK(show.report(1).carried);
        CHECK(show.report(1).who == "two");
        CHECK(says(show.report(0).notes, "takes it at") == (early > 0.0));
        seek.seekTo(5.5);
        CHECK(same(seek.place(), show.place()));
    }
}

TEST_CASE("an edit of what is carried, or of who carries it, is seen in what is carried", "[contact][seq][adr3254]") {
    const Scene s;
    Show show(s);
    show.playTo(3.5);
    const scene::Transform left = show.place();
    seq::Sequence other = piece(s); // another walk: the same plans, on other keys
    for (seq::ActorKey& k : other.actors.back().keys) {
        k.position.x += k.timeSeconds > 2.0 ? 1.0f : 0.0f;
    }
    REQUIRE(show.engine.setSequence(other).has_value());
    show.draw(show.next);
    CHECK(glm::length(show.place().position - left.position) > 0.2f);
    Show fresh(s);
    REQUIRE(fresh.engine.setSequence(other).has_value());
    fresh.seekTo(static_cast<double>(show.next - 1) / 60.0);
    CHECK(same(fresh.place(), show.place()));
    // And moved out of the hand's reach, it is not taken.
    params::IParameter* const place = show.engine.params().find("nodes/box/position");
    REQUIRE(place != nullptr);
    place->setBaseComponent(1, place->baseComponent(1) + 1.0f);
    show.playTo(4.0);
    CHECK_FALSE(show.report().carried);
    CHECK(same(show.place(), show.comp().nodeUncarriedWorldTransform(*show.comp().findNode("box"))));
}

TEST_CASE("hips on a seat and a back on a wall are contacts of their own kind", "[contact][seq][adr3250][adr3254]") {
    for (const bool sits : {true, false}) {
        for (const double past : {0.0, 0.08}) {
            Scene s;
            s.carry = false;
            s.joint = sits ? "hips" : "spine";
            const glm::vec3 away = sits ? glm::vec3(0.0f, -1.0f, 0.0f) : aboutUp(kFaces) * glm::vec3(0.0f, 0.0f, -1.0f); // a seat below, a wall behind
            const glm::vec3 at = kStands + aboutUp(kFaces) * placesOf(turning(kTake))[sits ? biped::Hips : biped::Spine] + away * (0.1f + static_cast<float>(past));
            s.box = {{"position", {at.x, at.y, at.z}}};
            Show show(s);
            show.playTo(4.0);
            const contact::ContactLog& log = show.comp().contacts()->log();
            std::size_t seen = 0;
            for (std::size_t i = 0; i < log.records().size(); ++i) {
                const contact::Record& r = log.records()[i];
                if (r.origin != contact::Origin::Authored) {
                    continue;
                }
                ++seen;
                INFO(s.joint << " " << past << ": gap " << r.gap);
                CHECK(r.kind == contact::Kind::Body);
                CHECK(log.name(r.other) == "box");
                CHECK(r.begin == kStart + kTake);
                CHECK((r.state == contact::State::Touched) == (past == 0.0));
                CHECK(std::abs(static_cast<double>(r.gap) - past) < 2e-3);
            }
            CHECK(seen == 1);
        }
    }
}

TEST_CASE("carry in the file", "[contact][seq][adr3254]") {
    const json saved = piece(Scene{}).toJson();
    CHECK(saved.dump().find("\"carry\":true") != std::string::npos);
    const auto again = seq::Sequence::fromJson(saved);
    REQUIRE(again.has_value());
    CHECK(again->toJson() == saved);
    Scene plain;
    plain.carry = false;
    CHECK(piece(plain).toJson().dump().find("carry") == std::string::npos);
    for (const json& bad : {json{{"carry", 1}}, json{{"carry", true}, {"with", {{"node", "box"}, {"instance", 2}}}},
                            json{{"carry", true}, {"with", {{"actor", "B"}, {"joint", "hand.r"}}}}}) {
        json one{{"from", 1.0}, {"to", 2.0}, {"joint", "hand.r"}, {"with", {{"node", "box"}}}};
        one.update(bad);
        INFO(one.dump());
        CHECK_FALSE(seq::plannedContactsFromJson(json::array({one})).has_value());
    }
}

TEST_CASE("a person who drags a carried thing moves its own place, by what they dragged", "[contact][seq][ui][editor][gizmo][adr3254]") {
    const Scene s;
    Show show(s);
    show.draw(0);
    const scene::Transform authored = show.place();
    show.playTo(2.3);
    const long long now = show.next - 1;
    const scene::Transform held = show.place();
    REQUIRE(glm::length(held.position - authored.position) > 0.2f);

    app::EditSystem edits;
    ui::Selection selection;
    ui::WorldEditor editor{selection};
    editor.attachEdits(edits);
    api::LocalHost host{show.engine};
    edits.attach(&show.engine);
    auto made = ui::session::OperatorSession::create(host, show.engine, edits, ui::session::operatorSessionOptions({}));
    REQUIRE(made.has_value());
    (*made)->session().pump();
    ui::session::SessionClient client((*made)->session());
    ui::session::AvailabilityCache availability((*made)->session());
    ui::edit::GizmoSession gizmo(client, availability);
    editor.attachGizmoSession(gizmo);
    editor.gizmoMode = ui::GizmoMode::Move;
    editor.selection.set("box");
    const auto frame = [&] { // as Studio draws while the film is paused
        (*made)->session().pump();
        client.beginFrame();
        show.draw(now, true);
    };

    scene::Camera camera;
    camera.target = held.position;
    camera.position = held.position + glm::vec3(0.0f, 1.0f, 4.0f);
    camera.lens.useExplicitFov = true;
    camera.fovYRadians = 0.87f;
    constexpr float kAspect = 16.0f / 9.0f;
    ui::EditorInput input;
    input.overCanvas = true;
    editor.update(show.engine, nullptr, camera, kAspect, input);
    REQUIRE(editor.visuals().showGizmo);
    CHECK(glm::length(editor.visuals().gizmo.origin - held.position) < 0.2f); // the handles are on it, in the hand
    const auto [from, to] = ui::axisSegment(editor.visuals().gizmo, ui::GizmoHandle::AxisX);
    const auto along = [&, a = from, b = to](float t) { return ui::projectPoint(camera, kAspect, a + (b - a) * t).ndc; };
    float grab = 0.0f;
    for (float t = 0.3f; t < 0.9f && grab == 0.0f; t += 0.04f) {
        grab = ui::pickHandle(camera, kAspect, editor.visuals().gizmo, ui::GizmoMode::Move, along(t), ui::kHandlePickRadius) == ui::GizmoHandle::AxisX ? t : 0.0f;
    }
    REQUIRE(grab > 0.0f);
    input.ndc = along(grab);
    input.leftPressed = input.leftDown = true;
    editor.update(show.engine, nullptr, camera, kAspect, input);
    REQUIRE(gizmo.dragging());
    input.leftPressed = false;
    const float arm = glm::length(to - from);
    for (int i = 1; i <= 8; ++i) {
        input.ndc = along(grab + 0.05f * static_cast<float>(i));
        editor.update(show.engine, nullptr, camera, kAspect, input);
        frame();
    }
    input.leftDown = false;
    input.leftReleased = true;
    editor.update(show.engine, nullptr, camera, kAspect, input);
    frame();
    input.leftReleased = false;
    for (int i = 0; i < 40; ++i) { // and at rest
        editor.update(show.engine, nullptr, camera, kAspect, input);
        frame();
    }

    const params::IParameter* const place = show.engine.params().find("nodes/box/position");
    REQUIRE(place != nullptr);
    const glm::vec3 own(place->baseComponent(0), place->baseComponent(1), place->baseComponent(2));
    INFO("dragged by " << 0.4f * arm << ", its own place went by " << own.x - authored.position.x);
    CHECK(std::abs(own.x - authored.position.x - 0.4f * arm) < 0.02f);
    CHECK(std::abs(own.y - authored.position.y) < 1e-4f);
    CHECK(std::abs(own.z - authored.position.z) < 1e-4f);
    // It is out of the hand's reach there, so it is not taken any more: it is seen where it was put, and the reason is there to read.
    CHECK_FALSE(show.report().carried);
    CHECK(show.report().why.find("cm from it") != std::string::npos);
    CHECK(glm::length(show.place().position - own) < 1e-5f);
    // The file has that place and no other.
    const fs::path file = fs::temp_directory_path() / "avgen_carrying_dragged.json";
    REQUIRE(show.engine.writeProjectCopy(file).has_value());
    Show again(s);
    REQUIRE(again.engine.loadProject(file).has_value());
    const params::IParameter* const read = again.engine.params().find("nodes/box/position");
    REQUIRE(read != nullptr);
    CHECK(glm::length(glm::vec3(read->baseComponent(0), read->baseComponent(1), read->baseComponent(2)) - own) < 1e-5f);
    fs::remove(file);
    // One undo, and the hand has it again.
    REQUIRE(edits.history().undoSize() == 1);
    REQUIRE(edits.execute(app::EditAction::Undo, show.engine));
    for (int i = 0; i < 40; ++i) {
        frame();
    }
    CHECK(show.report().carried);
    CHECK(glm::length(show.place().position - held.position) < 1e-5f);
}

TEST_CASE("a thing that was carried leaves its mark where it is set down", "[contact][seek][seq][adr3246][adr3254]") {
    Scene s;
    s.floor = 0.0;
    s.rules = json::parse(R"([{"name": "dent", "when": {"kind": ["landing", "object"]}, "do": [{"mark": {"depth": 0.05}}]}])");
    Show play(s);
    Show seek(s);
    const auto near = [](Show& show) {
        std::size_t under = 0;
        const glm::vec3 at = show.place().position;
        for (const scene::ContactMark& m : show.comp().scene().answers.marks) {
            under += glm::length(glm::vec2(m.at.x - at.x, m.at.z - at.z)) < 0.12f && at.y - m.at.y > 0.05f ? 1 : 0;
        }
        return under;
    };
    play.playTo(2.4);
    CHECK(near(play) == 0);
    play.playTo(4.0);
    CHECK(near(play) == 1);
    seek.seekTo(4.0);
    CHECK(near(seek) == 1);
    CHECK(play.comp().scene().answers.marks.size() == seek.comp().scene().answers.marks.size());
    seek.seekTo(2.4);
    CHECK(near(seek) == 0);
}
