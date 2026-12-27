// A hand that lets go of what it carries (ADR-3255): it falls, or it is thrown to a place, and where it is at a second does not
// depend on how that second was reached. The figure and the box are those of the carrying tests: it lets go in mid-stride.

#include "api/session.hpp"
#include "contact/recorder.hpp"
#include "params/parameter.hpp"
#include "scene/composition.hpp"
#include "seq/sequence.hpp"
#include "support/carrying.hpp"

#include <catch2/catch_test_macros.hpp>
#include <glm/gtc/quaternion.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>

using namespace avgen;
using namespace avgen::testsupport;
using namespace avgen::testsupport::carrying;

namespace {

constexpr double kGone = kStart + kLet; // the second it is let go

Scene falling(double floor, json release = "fall") {
    Scene s;
    s.floor = floor;
    s.contact = {{"release", std::move(release)}};
    return s;
}

double topOf(const Scene& s) { // the floor's
    const json all = document(s);
    for (const json& n : all["nodes"]) {
        if (n["name"] == "floor") {
            return n["position"][1].get<double>() + 0.05;
        }
    }
    return 0.0;
}

float lowest(const scene::Transform& t) { // the box's lowest corner
    float low = 1e9f;
    for (int k = 0; k < 8; ++k) {
        const glm::vec3 c((k & 1) != 0 ? 0.1f : -0.1f, (k & 2) != 0 ? 0.1f : -0.1f, (k & 4) != 0 ? 0.1f : -0.1f);
        low = std::min(low, (t.position + t.rotation * c).y);
    }
    return low;
}

bool says(const std::vector<std::string>& notes, const std::string& words) {
    return std::any_of(notes.begin(), notes.end(), [&](const std::string& n) { return n.find(words) != std::string::npos; });
}

std::string all(const scene::Composition::CarryReport& r) {
    std::string out = r.why + " | " + r.flight.why;
    for (const std::string& n : r.notes) {
        out += "\n  " + n;
    }
    return out;
}

json block(const std::string& name, const glm::vec3& at, const glm::vec3& size) {
    return {{"name", name}, {"kind", "procedural"}, {"tags", {"solid"}}, {"position", {at.x, at.y, at.z}},
            {"procedural", {{"source", {{"kind", "box"}, {"size", {size.x, size.y, size.z}}}}, {"distribution", {{"kind", "single"}}}}}};
}

} // namespace

TEST_CASE("what a hand lets go leaves with its speed, falls and comes to rest", "[contact][seq][adr3255]") {
    for (const double fps : {60.0, 24.0}) {
        const Scene s = falling(0.8);
        const auto top = static_cast<float>(topOf(s));
        Show show(s, fps);
        INFO("at " << fps);
        show.playTo(2.0);
        INFO(all(show.report()));
        REQUIRE(show.report().carried);
        REQUIRE(show.report().flight.flies);
        const auto& flight = show.report().flight;
        CHECK(flight.landsAt > kGone + 0.3);
        CHECK(flight.landsAt < kGone + 0.5);
        CHECK(flight.ground == "floor");
        CHECK(flight.rests < 7.0);
        scene::Transform before = show.place();
        glm::vec3 speed(0.0f);
        const auto dt = static_cast<float>(1.0 / fps);
        for (long long f = show.next; f <= std::llround(7.0 * fps); ++f) {
            show.draw(f);
            const double now = static_cast<double>(f) / fps;
            const scene::Transform is = show.place();
            INFO("at " << now);
            const glm::vec3 then = (is.position - before.position) / dt;
            if (now > kGone - 0.1 && now < flight.landsAt) {
                CHECK(glm::length(then - speed) < (9.81f * dt) + 0.25f); // its speed does not jump as the hand lets go
            }
            CHECK(lowest(is) > top - 0.005f);
            if (now > flight.rests + 1.0 / fps) {
                CHECK(same(is, before));
            }
            speed = then;
            before = is;
        }
        CHECK(std::abs(lowest(before) - top) < 0.005f);
        CHECK(glm::length(before.position - flight.place) < 0.001f);
        CHECK(show.report().down == scene::Composition::CarryReport::Down::Rests);
    }
}

TEST_CASE("a still hand drops a thing straight down", "[contact][seq][adr3255]") {
    Scene s = falling(0.8);
    s.walks = false;
    s.to = 2.9;
    Show show(s);
    show.playTo(kStart + 2.9);
    const glm::vec3 from = show.place().position;
    show.playTo(6.0);
    INFO(all(show.report()));
    REQUIRE(show.report().flight.flies);
    const glm::vec3 at = show.place().position;
    CHECK(glm::length(glm::vec2(at.x - from.x, at.z - from.z)) < 0.01f);
    CHECK(from.y - at.y > 0.7f);
}

TEST_CASE("a thing that was let go is in one place at one second, however it was reached", "[contact][seek][determinism][seq][adr3255]") {
    for (const bool thrown : {false, true}) {
        Scene s = falling(0.8);
        if (thrown) {
            const auto top = static_cast<float>(topOf(s));
            s.contact = {{"release", {{"to", {kGoes.x + 1.5f, top, kGoes.z}}, {"height", 0.5}, {"spin", 1.0}}}};
        }
        s.rules = json::parse(R"([{"name": "dent", "when": {"kind": ["landing", "object"]}, "do": [{"mark": {"depth": 0.05}}]}])");
        Show play(s);
        std::vector<double> times{kGone + 0.05, kGone + 0.3, kGone + 0.6, kGone + 1.0, 6.5};
        for (const double at : times) {
            play.playTo(at);
            Show seek(s);
            seek.seekTo(at);
            INFO((thrown ? "thrown, at " : "falls, at ") << at << '\n' << all(play.report()));
            REQUIRE(play.report().flight.flies);
            CHECK(same(play.place(), seek.place()));
            CHECK(play.comp().contacts()->log() == seek.comp().contacts()->log());
            CHECK(play.comp().scene().answers.marks.size() == seek.comp().scene().answers.marks.size());
        }
        const scene::Transform rests = play.place();
        play.seekTo(kGone + 0.3); // back into its flight, as a loop does, and on from there
        Show seek(s);
        seek.seekTo(kGone + 0.3);
        CHECK(same(play.place(), seek.place()));
        play.playTo(6.5);
        CHECK(same(play.place(), rests));
    }
}

TEST_CASE("a throw comes down first where it was thrown to", "[contact][seq][adr3255]") {
    Scene s = falling(0.8);
    const auto top = static_cast<float>(topOf(s));
    for (const double height : {0.2, 0.8}) {
        const glm::vec3 to(kGoes.x + 1.7f, top, kGoes.z - 0.6f);
        s.contact = {{"release", {{"to", {to.x, to.y, to.z}}, {"height", height}, {"spin", 0.7}}}};
        Show show(s);
        show.playTo(kGone);
        const float from = show.place().position.y;
        INFO(height << ' ' << all(show.report()));
        const auto flight = show.report().flight;
        REQUIRE(flight.flies);
        CHECK(glm::length(flight.landsOn - to) < 0.01f);
        CHECK(flight.missed.value_or(1.0f) < 0.01f);
        CHECK(show.report().notes.empty());
        float most = 0.0f;
        while (static_cast<double>(show.next) / 60.0 < flight.landsAt) {
            show.draw(show.next);
            most = std::max(most, show.place().position.y - from);
        }
        CHECK(std::abs(static_cast<double>(most) - height) < 0.05);
    }
    // On a block, over a wall, and into it.
    const glm::vec3 to(kGoes.x + 1.7f, top + 0.3f, kGoes.z);
    s.nodes = json::array({block("block", {to.x, top + 0.15f, to.z}, {0.8f, 0.3f, 0.8f}), block("wall", {to.x - 0.8f, top + 0.5f, to.z}, {0.05f, 1.0f, 3.0f})});
    s.contact = {{"release", {{"to", {to.x, to.y, to.z}}, {"height", 0.9}}}};
    Show over(s);
    over.playTo(6.5);
    INFO(all(over.report()));
    CHECK(over.report().flight.ground == "block");
    CHECK(over.report().flight.missed.value_or(1.0f) < 0.01f);
    s.contact = {{"release", {{"to", {to.x, top, to.z + 1.0f}}, {"height", 0.05}}}};
    Show into(s);
    into.playTo(6.5);
    INFO(all(into.report()));
    CHECK(into.report().flight.ground == "wall");
    CHECK(says(into.report().notes, "it meets wall first"));
    CHECK(into.place().position.x < to.x - 0.8f); // on this side of it
    // And one that cannot get there stays in the hand's last place.
    s.contact = {{"release", {{"to", {to.x, top + 3.0f, to.z}}, {"height", 0.2}}}};
    Show up(s);
    up.playTo(5.0);
    CHECK_FALSE(up.report().flight.flies);
    CHECK(up.report().flight.why.find("does not get up to") != std::string::npos);
    CHECK(up.report().carried);
}

TEST_CASE("each landing of a thing that bounces is weaker than the one before", "[contact][seq][adr3238][adr3255]") {
    Scene s = falling(0.9, json{{"bounce", 0.6}});
    s.walks = false;
    s.to = 2.9;
    s.rules = json::parse(R"([{"name": "ring", "when": {"kind": ["landing", "object"], "entity": "box"}, "do": [{"mark": {"depth": 0.05}}]}])");
    Show show(s);
    show.playTo(6.5);
    const contact::ContactLog& log = show.comp().contacts()->log();
    std::vector<float> speeds;
    std::vector<float> felt;
    for (std::size_t i = 0; i < log.records().size(); ++i) {
        const contact::Record& r = log.records()[i];
        if (log.name(r.entity) == "box" && log.name(r.other) == "floor" && r.kind == contact::Kind::Landing) {
            speeds.push_back(r.speed);
            felt.push_back(r.intensity);
        }
    }
    INFO(all(show.report()));
    std::string heard;
    for (const float v : speeds) {
        heard += std::to_string(v) + ' ';
    }
    INFO(heard);
    REQUIRE(speeds.size() >= 3);
    CHECK(std::is_sorted(speeds.rbegin(), speeds.rend()));
    CHECK(std::is_sorted(felt.rbegin(), felt.rend()));
    CHECK(std::abs(speeds.front() - std::sqrt(2.0f * 9.81f * 0.9f)) < 0.3f);
}

TEST_CASE("a hand takes a thing out of the air, and nothing jumps", "[contact][seek][seq][adr3255]") {
    // Thrown up to where the same hand will be a third of a second later, and taken there.
    constexpr double kAgain = 2.95;
    Scene held;
    held.contact = {{"to", kAgain}};
    Show there(held);
    there.playTo(kStart + kAgain + 0.1);
    const glm::vec3 to = there.place().position;
    const auto scene = [&](double past) {
        Scene s;
        s.floor = 0.8;
        const double falls = kAgain - kLet;
        const double height = 9.81 * falls * falls / 8.0;
        json first{{"from", kTake}, {"to", kLet}, {"joint", "hand.r"}, {"with", {{"node", "box"}}}, {"carry", true},
                   {"release", {{"to", {static_cast<double>(to.x) + past, static_cast<double>(to.y), static_cast<double>(to.z)}}, {"height", height}}}};
        json second{{"from", kAgain}, {"to", 2.99}, {"joint", "hand.r"}, {"with", {{"node", "box"}}}, {"carry", true}};
        s.cue = {{"contacts", json::array({first, second})}};
        return s;
    };
    Show show(scene(0.0));
    show.playTo(2.0);
    glm::vec3 before = show.place().position;
    while (show.next < 300) {
        show.draw(show.next);
        const glm::vec3 is = show.place().position;
        INFO("at " << static_cast<double>(show.next - 1) / 60.0);
        CHECK(glm::length(is - before) < 0.06f);
        before = is;
    }
    REQUIRE(show.comp().carryReports().size() == 2);
    INFO(all(show.report(0)) << '\n' << all(show.report(1)));
    CHECK(show.report(0).flight.taken);
    CHECK(show.report(0).flight.passesAt.has_value());
    CHECK(says(show.report(0).notes, "nothing to come down on where it is thrown to"));
    CHECK(show.report(1).carried);
    Show seek(scene(0.0));
    seek.seekTo(299.0 / 60.0);
    CHECK(same(seek.place(), show.place()));
    // Half a metre off, the hand closes on nothing, says by how much, and the thing goes on to the ground.
    Show missed(scene(0.5));
    missed.playTo(6.5);
    INFO(all(missed.report(1)));
    CHECK_FALSE(missed.report(1).carried);
    CHECK(missed.report(1).why.find("the hand stopped") != std::string::npos);
    CHECK(missed.place().position.y < to.y - 0.6f);
}

TEST_CASE("what moves or floats is no ground for a thing that was let go, and that is said", "[contact][seq][adr3255]") {
    Scene s = falling(0.8);
    const auto top = static_cast<float>(topOf(s));
    const glm::vec3 to(kGoes.x + 1.7f, top + 0.3f, kGoes.z);
    s.contact = {{"release", {{"to", {to.x, to.y, to.z}}, {"height", 0.5}}}};
    SECTION("a cart that rolls by") {
        s.nodes = json::array({block("cart", {to.x, top + 0.15f, to.z}, {1.2f, 0.3f, 1.2f})});
        s.actors = json::array({{{"id", "C"}, {"node", "cart"},
                                 {"keys", json::array({{{"time", 0.0}, {"position", {to.x - 0.3f, top + 0.15f, to.z}}}, {{"time", 8.0}, {"position", {to.x + 0.5f, top + 0.15f, to.z}}}})}}});
        Show show(s);
        show.playTo(5.0);
        INFO(all(show.report()));
        CHECK(show.report().carried);
        CHECK_FALSE(show.report().flight.flies);
        CHECK(show.report().flight.why.find("cart, which moves") != std::string::npos);
        // Not aimed at it, it goes through.
        s.contact = {{"release", {{"to", {to.x, top, to.z}}, {"height", 0.5}}}};
        Show past(s);
        past.playTo(5.0);
        INFO(all(past.report()));
        CHECK(past.report().flight.flies);
        CHECK(says(past.report().notes, "it goes through cart"));
    }
    SECTION("a deck that floats") {
        s.clouds = {{"lobes", json::array({{{"c", {0.0, 900.0, 0.0}}, {"r", 1.0}}})},
                    {"bobs", json::array({{{"name", "isle"}, {"amplitude", {0.0, 0.004, 0.0}}, {"period", 3.0}}})}};
        json deck = block("deck", {to.x, top + 0.15f, to.z}, {1.2f, 0.3f, 1.2f});
        deck["bob"] = "isle";
        s.nodes = json::array({deck});
        Show show(s);
        show.playTo(5.0);
        INFO(all(show.report()));
        CHECK_FALSE(show.report().flight.flies);
        CHECK(show.report().flight.why.find("deck, which floats") != std::string::npos);
    }
}

TEST_CASE("a thing that was let go sinks in water and is brought to rest on a slope, and both are said", "[contact][seq][adr3238][adr3255]") {
    SECTION("water") {
        Scene s = falling(0.8);
        s.floor.reset();
        s.rules = json::parse(R"([{"name": "splash", "when": {"kind": ["landing"], "entity": "box", "surface": "water"}, "do": [{"burst": {"look": "splash"}}]}])");
        s.nodes = json::array({{{"name", "sea"}, {"kind", "terrain"},
                                {"terrain", {{"chunkSize", 32.0}, {"resolution", 16}, {"lodLevels", 1}, {"viewDistance", 200.0}, {"water", {{"enabled", true}}}}},
                                {"world", {{"name", "a pool"}, {"seed", 7u}, {"size", {120.0, 120.0}}, {"baseHeight", -1.5}, {"erosion", 0.0}, {"seaLevel", -0.4}, {"layers", {{{"frequency", 0.05}, {"amplitude", 0.0}}}}, {"features", json::array()}}}}});
        Show show(s);
        show.playTo(6.5);
        INFO(all(show.report()));
        REQUIRE(show.report().flight.flies);
        CHECK(says(show.report().notes, "sinks to the bottom: nothing that is let go floats"));
        CHECK(show.place().position.y < -1.2f);
        const contact::ContactLog& log = show.comp().contacts()->log();
        std::vector<contact::With> met;
        for (std::size_t i = 0; i < log.records().size(); ++i) {
            const contact::Record& r = log.records()[i];
            if (log.name(r.entity) == "box" && r.kind == contact::Kind::Landing) {
                met.push_back(r.with);
                if (r.with == contact::With::Water) {
                    CHECK(std::abs(r.point.y + 0.4f) < 0.02f);
                    CHECK(r.speed > 2.5f);
                }
            }
        }
        REQUIRE(met.size() >= 2);
        CHECK(met.front() == contact::With::Water);
        CHECK(std::count(met.begin(), met.end(), contact::With::Water) == 1);
    }
    SECTION("a slope") {
        Scene s = falling(0.8);
        s.floor.reset();
        json slope = block("slope", {kGoes.x, -0.6f, kGoes.z}, {60.0f, 0.1f, 60.0f});
        slope["rotation"] = {0.0, 0.0, -38.0}; // steeper than it can lie on
        s.nodes = json::array({slope});
        Show show(s);
        show.playTo(4.0);
        INFO(all(show.report()));
        REQUIRE(show.report().flight.flies);
        CHECK(says(show.report().notes, "it is brought to rest little by little"));
        CHECK(show.report().flight.rests < kGone + 9.0);
        show.playTo(show.report().flight.rests + 0.1);
        const scene::Transform rests = show.place();
        show.playTo(show.report().flight.rests + 0.5);
        CHECK(same(show.place(), rests));
    }
}

TEST_CASE("a flight is worked out again when what it depends on is edited, and not for anything else", "[contact][seq][adr3251][adr3255]") {
    Scene s = falling(0.8);
    s.nodes = json::array({block("post", {5.0f, 0.5f, 5.0f}, {0.1f, 1.0f, 0.1f})});
    Show show(s);
    show.playTo(6.5);
    const scene::Transform first = show.place();
    params::IParameter* const ground = show.engine.params().find("nodes/floor/position");
    REQUIRE(ground != nullptr);
    // The ground, 30 cm lower.
    ground->setBaseComponent(1, ground->baseComponent(1) - 0.3f);
    show.playTo(7.2);
    CHECK(first.position.y - show.place().position.y > 0.25f);
    Show fresh(s);
    params::IParameter* const same1 = fresh.engine.params().find("nodes/floor/position");
    same1->setBaseComponent(1, same1->baseComponent(1) - 0.3f);
    fresh.seekTo(static_cast<double>(show.next - 1) / 60.0);
    CHECK(same(fresh.place(), show.place()));
    // The thing's size, its release, and the walk of who throws it.
    params::IParameter* const size = show.engine.params().find("nodes/box/scale");
    REQUIRE(size != nullptr);
    const float before = show.place().position.y;
    for (std::size_t c = 0; c < 3; ++c) {
        size->setBaseComponent(c, 0.9f);
    }
    show.playTo(7.6);
    CHECK(std::abs(before - show.place().position.y - 0.01f) < 0.003f);
    s.contact = {{"release", {{"bounce", 0.7}}}};
    const auto rests = show.report().flight.rests;
    REQUIRE(show.engine.setSequence(piece(s)).has_value());
    show.draw(show.next);
    CHECK(show.report().flight.rests != rests);

    // A post far off is moved: the contacts are set up again, and the way that is known is kept.
    show.playTo(8.2);
    const std::uint64_t worked = show.comp().flightsWorkedOut();
    CHECK(worked >= 4);
    params::IParameter* const post = show.engine.params().find("nodes/post/position");
    REQUIRE(post != nullptr);
    const std::uint64_t before2 = show.comp().contactSetUps();
    post->setBaseComponent(0, 5.5f);
    show.playTo(8.9);
    CHECK(show.comp().contactSetUps() > before2);
    CHECK(show.report().flight.flies);
    CHECK(show.comp().flightsWorkedOut() == worked);
    post->setBaseComponent(0, show.place().position.x); // and into its way
    post->setBaseComponent(2, show.place().position.z);
    show.playTo(9.5);
    CHECK(show.comp().flightsWorkedOut() > worked);
    post->setBaseComponent(0, 5.0f);
    post->setBaseComponent(2, 5.0f);
    show.playTo(10.1);

    // During a show nothing is worked out, and afterwards it is.
    const std::uint64_t setUps = show.comp().contactSetUps();
    const float is = show.place().position.y;
    show.engine.setPerforming(true);
    ground->setBaseComponent(1, ground->baseComponent(1) - 0.2f);
    for (int k = 0; k < 30; ++k) {
        show.draw(show.next);
    }
    CHECK(show.comp().contactSetUps() == setUps);
    CHECK(show.place().position.y == is);
    show.engine.setPerforming(false);
    show.draw(show.next);
    show.draw(show.next);
    CHECK(is - show.place().position.y > 0.15f);
}

TEST_CASE("where a thing falls to is written nowhere", "[contact][seq][project][undo][adr3255]") {
    const Scene s = falling(0.8);
    Show show(s);
    const std::filesystem::path file = std::filesystem::temp_directory_path() / "avgen_throwing_saved.json";
    const auto saved = [&] {
        REQUIRE(show.engine.writeProjectCopy(file).has_value());
        std::ifstream in(file, std::ios::binary);
        std::stringstream text;
        text << in.rdbuf();
        return text.str();
    };
    const auto base = [&] {
        std::vector<float> out;
        for (const params::IParameter* const p : show.engine.params().ordered()) {
            for (std::size_t c = 0; c < p->componentCount(); ++c) {
                out.push_back(p->baseComponent(c));
            }
        }
        return out;
    };
    show.draw(0);
    const std::string first = saved();
    const std::vector<float> values = base();
    CHECK(first.find("\"release\": \"fall\"") != std::string::npos);
    for (const double at : {kGone + 0.2, 6.5}) {
        show.playTo(at);
        CHECK(saved() == first);
        CHECK(base() == values);
    }
    std::filesystem::remove(file);
}

TEST_CASE("release in the file", "[contact][seq][adr3255]") {
    const auto read = [](const json& release, bool carry = true) {
        json one{{"from", 1.0}, {"to", 2.0}, {"joint", "hand.r"}, {"with", {{"node", "box"}}}, {"release", release}};
        if (carry) {
            one["carry"] = true;
        }
        return seq::plannedContactsFromJson(json::array({one}));
    };
    for (const json& good : {json("fall"), json{{"bounce", 0.5}}, json{{"to", {1.0, 0.0, 2.0}}}, json{{"to", {1.0, 0.0, 2.0}}, {"height", 0.75}, {"bounce", 0.0}, {"spin", -1.5}}}) {
        Scene s;
        s.contact = {{"release", good}};
        const json saved = piece(s).toJson();
        INFO(good.dump());
        CHECK(saved.at("actors").back().at("clips")[0].at("contacts")[0].at("release") == good);
        const auto again = seq::Sequence::fromJson(saved);
        REQUIRE(again.has_value());
        CHECK(again->toJson() == saved);
    }
    CHECK(piece(Scene{}).toJson().dump().find("release") == std::string::npos);
    for (const json& bad : {json("drop"), json(true), json{{"to", {1.0, 2.0}}}, json{{"to", "there"}}, json{{"height", 1.0}}, json{{"bounce", 1.5}}, json{{"bounce", -0.1}},
                            json{{"spin", 100.0}}, json{{"speed", 2.0}}, json{{"to", {1.0, 0.0, 2.0}}, {"height", -1.0}}}) {
        INFO(bad.dump());
        CHECK_FALSE(read(bad).has_value());
    }
    const auto loose = read("fall", false);
    REQUIRE_FALSE(loose.has_value());
    CHECK(loose.error().message.find("goes with \"carry\": true") != std::string::npos);
}

TEST_CASE("an agent is told where a thing comes down", "[contact][seq][api][adr3255]") {
    const Scene s = falling(0.8);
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
    const json& release = answer.result.at("carry").at("release");
    CHECK(release.at("flies") == true);
    CHECK(release.at("lands").at("on") == "floor");
    CHECK(release.at("lands").at("at").get<double>() > kGone);
    CHECK(release.at("rests").at("at").get<double>() > release.at("lands").at("at").get<double>());
    CHECK_FALSE(answer.result.at("carry").contains("letGo"));
}
