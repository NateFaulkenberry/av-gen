// A hand that takes a thing along (ADR-3254): from the touch to the planned second the thing is where the hand has it, and
// then where the hand left it, whichever way that second was reached.
//
// A made-up body turns from the hips, so its rigid arm swings a hand through half a metre, and its actor walks and turns
// meanwhile. The thing is a box whose face is at the hand at the second of the touch.

#include "api/session.hpp"
#include "app/engine.hpp"
#include "contact/recorder.hpp"
#include "core/time.hpp"
#include "scene/composition.hpp"
#include "seq/sequence.hpp"
#include "support/made_up_take.hpp"
#include "ui/world_edit.hpp"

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
namespace fs = std::filesystem;
using nlohmann::json;
using Down = scene::Composition::CarryReport::Down;

namespace {

constexpr double kStart = 0.5137; // the cue: never on a frame
constexpr double kTake = 1.0;     // of the clip
constexpr double kLet = 2.6;
constexpr double kLong = 3.0;

std::vector<scene::Transform> turning(double t) {
    Stander s;
    const auto x = static_cast<float>(std::clamp((t - kTake) / (kLet - kTake), 0.0, 1.0));
    s.yaw = 1.2f * x * x * (3.0f - 2.0f * x);
    s.hips.y = 0.86f - 0.1f * x;
    return stand(s);
}

fs::path figure() {
    static const fs::path file =
        writeRigGlb("carrying", biped::joints(), {clipOf("take", turning, 91), clipOf("idle", [](double t) { return atEase(t); }, 61)});
    return file;
}

const glm::vec3 kStands{0.4f, 0.0f, -0.3f};
constexpr float kFaces = 30.0f; // degrees
const glm::vec3 kGoes{1.9f, 0.0f, 0.8f};
constexpr float kFacesThen = 75.0f;

glm::quat aboutUp(float degrees) { return glm::angleAxis(glm::radians(degrees), glm::vec3(0.0f, 1.0f, 0.0f)); }

struct Scene {
    double past = 0.0;           // metres the box is further than the hand
    std::optional<double> floor; // metres the ground is under where the box is let go
    std::string joint = "hand.r";
    json contact;                // merged over the contact
    json cue;                    // merged over the cue
    json then;                   // another cue
    json box;                    // merged over the box's node
    json nodes = json::array();
    json actors = json::array();
    json lights = json::array();
    bool entity = false;
    bool carry = true;
    double from = kTake;
    double to = kLet;
};

glm::vec3 handThen() { return kStands + aboutUp(kFaces) * placesOf(turning(kTake))[biped::HandR]; }

json document(const Scene& s) {
    json out{{"format", "avgen-scene"}, {"version", 1}, {"name", "carrying"}, {"entities", json::array()}, {"nodes", s.nodes}};
    out["nodes"].push_back({{"name", "one"}, {"kind", "gltf"}, {"asset", figure().string()}, {"position", {kStands.x, kStands.y, kStands.z}},
                            {"rotation", {0.0, kFaces, 0.0}}, {"animation", {{"state", "idle"}, {"blend", 0.1}, {"cullDistance", 0.0}}}});
    if (!s.lights.empty()) {
        out["lights"] = s.lights;
    }
    if (s.entity) {
        out["entities"].push_back({{"name", "one_body"}, {"node", "one"}, {"clips", {{"idle", "idle"}}}});
    }
    const glm::vec3 at = handThen() + aboutUp(kFaces) * glm::vec3(0.0f, 0.0f, 0.1f + static_cast<float>(s.past)); // 0.2 deep
    json box{{"name", "box"}, {"kind", "procedural"}, {"tags", {"solid"}}, {"position", {at.x, at.y, at.z}}, {"rotation", {0.0, kFaces, 0.0}},
             {"procedural", {{"source", {{"kind", "box"}, {"size", {0.2, 0.2, 0.2}}}}, {"distribution", {{"kind", "single"}}}}}};
    if (!s.box.is_null()) {
        box.merge_patch(s.box);
    }
    if (s.floor) {
        const double top = static_cast<double>(at.y) - 0.1 - 0.1 - *s.floor; // the hips have gone down by a tenth, and the box is 0.2 high
        out["nodes"].push_back({{"name", "floor"}, {"kind", "procedural"}, {"tags", {"solid"}}, {"position", {0.0, top - 0.05, 0.0}},
                                {"procedural", {{"source", {{"kind", "box"}, {"size", {12.0, 0.1, 12.0}}}}, {"distribution", {{"kind", "single"}}}}}});
    }
    out["nodes"].push_back(box); // last
    return out;
}

seq::Sequence piece(const Scene& s) {
    json contact{{"from", s.from}, {"to", s.to}, {"joint", s.joint}, {"with", {{"node", "box"}}}};
    if (s.carry) {
        contact["carry"] = true;
    }
    if (!s.contact.is_null()) {
        contact.merge_patch(s.contact);
    }
    json cue{{"time", kStart}, {"clip", "take"}, {"blend", 0.1}, {"playback", "once"}, {"adjust", "final"}, {"contacts", json::array({contact})}};
    if (!s.cue.is_null()) {
        cue.merge_patch(s.cue);
    }
    json clips = json::array({cue});
    if (!s.then.is_null()) {
        clips.push_back(s.then);
    }
    json keys = json::array();
    const auto key = [&](double t, const glm::vec3& at, float faces) {
        keys.push_back({{"time", t}, {"position", {at.x, at.y, at.z}}, {"rotation", {0.0, faces, 0.0}}, {"interp", "linear"}});
    };
    key(0.0, kStands, kFaces);
    key(1.8, kStands, kFaces);
    key(4.5, kGoes, kFacesThen); // still walking as it lets go
    key(9.0, kGoes, kFacesThen);
    json actors = s.actors;
    actors.push_back({{"id", "A"}, {"node", "one"}, {"clips", clips}, {"keys", keys}});
    auto made = seq::Sequence::fromJson(json{{"duration", 8.0}, {"actors", actors}});
    INFO((made ? std::string{} : made.error().message));
    REQUIRE(made.has_value());
    return *made;
}

struct Show {
    app::Engine engine{app::EngineMode::Offline};
    double fps;
    explicit Show(const Scene& s, double rate = 60.0) : fps(rate) {
        const auto set = engine.setCompositionJson(document(s));
        INFO((set ? std::string{} : set.error().message));
        REQUIRE(set.has_value());
        REQUIRE(engine.setSequence(piece(s)).has_value());
        engine.setDetailLimits(scene::DetailLimits::offlineDefault());
        engine.setSeekFrameRate(fps);
        engine.composition()->setContactRecording(true);
    }
    void draw(long long f, bool landing = false) {
        engine.update(FrameTime{static_cast<double>(f) / fps, f == 0 || landing ? 0.0 : 1.0 / fps, static_cast<std::uint64_t>(f)});
        next = f + 1;
    }
    void playTo(double seconds) {
        while (next <= std::llround(seconds * fps)) {
            draw(next);
        }
    }
    void seekTo(double seconds) {
        engine.seekSeconds(static_cast<double>(std::llround(seconds * fps)) / fps);
        draw(std::llround(seconds * fps), true);
    }
    [[nodiscard]] scene::Composition& comp() { return *engine.composition(); }
    [[nodiscard]] scene::Transform place(const std::string& node = "box") {
        const scene::CompositionNode* const n = comp().findNode(node);
        REQUIRE(n != nullptr);
        return comp().nodeWorldTransform(*n);
    }
    // Where the figure's joint is drawn, from the pose the rig was given.
    [[nodiscard]] glm::mat4 drawn(int joint, const std::string& node = "one") {
        const scene::CompositionNode* const n = comp().findNode(node);
        REQUIRE((n != nullptr && !n->rigs.empty()));
        const scene::SkinnedRig& rig = comp().scene().rigs[n->rigs.front()];
        std::vector<glm::mat4> model;
        scene::poseToModel(rig.skeleton, rig.pose, model);
        return comp().nodeWorldTransform(*n).matrix() * model[static_cast<std::size_t>(joint)];
    }
    [[nodiscard]] const scene::Composition::CarryReport& report(std::size_t i = 0) {
        REQUIRE(comp().carryReports().size() > i);
        return comp().carryReports()[i];
    }
    long long next = 0;
};

float apart(const glm::mat4& a, const glm::mat4& b) {
    float most = 0.0f;
    for (int c = 0; c < 4; ++c) {
        for (int r = 0; r < 4; ++r) {
            most = std::max(most, std::abs(a[c][r] - b[c][r]));
        }
    }
    return most;
}

bool same(const scene::Transform& a, const scene::Transform& b) { return a.position == b.position && a.rotation == b.rotation && a.scale == b.scale; }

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
