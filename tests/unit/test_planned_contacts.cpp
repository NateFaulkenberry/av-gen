// Contacts a performance was made to make (ADR-3284): the cue says when two hands meet, the record says whether they did.
//
// Two made-up bodies face each other. Each leans in and out, and their right hands meet at one second of the clip only,
// so a record measured a frame early or late says it by its gap.

#include "api/session.hpp"
#include "app/contact_scan.hpp"
#include "app/engine.hpp"
#include "contact/recorder.hpp"
#include "core/time.hpp"
#include "scene/composition.hpp"
#include "seq/sequence.hpp"
#include "support/log_capture.hpp"
#include "support/made_up_take.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cmath>
#include <filesystem>
#include <memory>

using namespace avgen;
using namespace avgen::testsupport;
namespace fs = std::filesystem;
using nlohmann::json;
using contact::Record;

namespace {

constexpr double kMeet = 1.0; // of the clip

fs::path model() {
    static const fs::path file = [] {
        const PoseAt lean = [](double t) {
            Stander s;
            s.hips.z = static_cast<float>(t < kMeet ? 0.6 * (t - kMeet) : 0.3 * (kMeet - t)); // it ends somewhere else than it starts
            return stand(s);
        };
        return writeRigGlb("planned", biped::joints(), {clipOf("lean", lean, 61), clipOf("idle", [](double t) { return atEase(t); }, 61)});
    }();
    return file;
}

struct Setup {
    std::string adjust = "final";
    double apart = 0.0; // metres more than they should be
    double start = 0.5137; // never on a frame
    double blend = 0.1;
    double speed = 1.0;
    double cutAt = 0.0;     // another cue for the first
    double otherCutAt = 0.0;
    bool planned = true;
    bool other = true;
    bool hidden = false; // the one who plans it
    double meet = kMeet;
    bool entities = false;
    std::string playback = "once";
};

json doc(const Setup& s) {
    // Turned about, the other's right hand is where this one's is.
    const glm::vec3 hand = placesOf(stand(Stander{}))[biped::HandR];
    json out{{"format", "avgen-scene"}, {"version", 1}, {"name", "planned"}, {"nodes", json::array()}, {"entities", json::array()}};
    const auto add = [&](const char* name, const glm::vec3& at, double yaw) {
        out["nodes"].push_back({{"name", name}, {"kind", "gltf"}, {"asset", model().string()}, {"position", {at.x, at.y, at.z}},
                                {"rotation", {0.0, yaw, 0.0}}, {"animation", {{"state", "idle"}, {"blend", 0.1}, {"cullDistance", 0.0}}}});
        if (s.entities) {
            out["entities"].push_back({{"name", std::string(name) + "_body"}, {"node", name}, {"clips", {{"idle", "idle"}}}});
        }
    };
    add("one", {}, 0.0);
    out["nodes"][0]["visible"] = !s.hidden;
    if (s.other) {
        add("two", {2.0f * hand.x, 0.0f, 2.0f * hand.z + static_cast<float>(s.apart)}, 180.0);
    }
    return out;
}

json contactsOf(double meet) {
    return json::array({{{"from", meet}, {"to", meet + 0.2}, {"joint", "hand.r"}, {"with", {{"actor", "B"}, {"joint", "hand.r"}}}}});
}

seq::Sequence piece(const Setup& s) {
    json actors = json::array();
    for (const char* id : {"A", "B"}) {
        const bool first = id[0] == 'A';
        json cue{{"time", s.start}, {"clip", "lean"}, {"speed", s.speed}, {"blend", s.blend}, {"playback", s.playback}, {"adjust", s.adjust}};
        if (first && s.planned) {
            cue["contacts"] = contactsOf(s.meet);
        }
        json clips = json::array({cue});
        if (const double cut = first ? s.cutAt : s.otherCutAt; cut > 0.0) {
            clips.push_back({{"time", cut}, {"clip", "idle"}, {"blend", 0.1}, {"adjust", "final"}});
        }
        const json place = doc(s)["nodes"][first || !s.other ? 0 : 1];
        json keys = json::array();
        for (const double t : {0.0, 8.0}) {
            keys.push_back({{"time", t}, {"position", place["position"]}, {"rotation", place["rotation"]}, {"interp", "linear"}});
        }
        actors.push_back({{"id", id}, {"node", first ? "one" : "two"}, {"clips", clips}, {"keys", keys}});
    }
    auto made = seq::Sequence::fromJson(json{{"duration", 6.0}, {"actors", actors}});
    REQUIRE(made.has_value());
    return *made;
}

struct Show {
    app::Engine engine{app::EngineMode::Offline};
    double fps;
    explicit Show(const Setup& s, double rate = 60.0) : fps(rate) {
        const auto set = engine.setCompositionJson(doc(s));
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
    [[nodiscard]] const contact::ContactLog& log() { return engine.composition()->contacts()->log(); }
    [[nodiscard]] std::vector<Record> hands() {
        std::vector<Record> out;
        for (std::size_t i = 0; i < log().records().size(); ++i) {
            if (log().records()[i].kind == contact::Kind::Hand) {
                out.push_back(log().records()[i]);
            }
        }
        return out;
    }
    long long next = 0;
};

} // namespace

TEST_CASE("two hands planned to meet are one record, at the planned second and not at a frame", "[contact][seq][adr3284]") {
    for (const bool entities : {false, true}) {
        for (const double fps : {60.0, 24.0}) {
            Setup s;
            s.entities = entities;
            Show show(s, fps);
            show.playTo(3.0);
            INFO(fps << " a second, " << (entities ? "driven" : "plain"));
            const std::vector<Record> hands = show.hands();
            REQUIRE(hands.size() == 1);
            const Record& r = hands.front();
            const contact::ContactLog& log = show.log();
            CHECK(log.name(r.entity) == (entities ? "one_body" : "one"));
            CHECK(log.name(r.other) == (entities ? "two_body" : "two"));
            CHECK(log.name(r.part) == "right_hand");
            CHECK(r.begin == s.start + kMeet);
            CHECK(std::abs(r.end - (s.start + kMeet + 0.2)) < 1e-9);
            CHECK(r.origin == contact::Origin::Authored);
            CHECK(r.with == contact::With::Character);
            CHECK(r.state == contact::State::Touched);
            CHECK(r.gap < 0.001f); // a frame early is 0.05 m
            CHECK(std::abs(r.speed - 1.2f) < 0.05f); // each leans in at 0.6 m a second
        }
    }
}

TEST_CASE("a planned contact is the same played, sought, scrubbed and rendered from part-way", "[contact][seek][determinism][seq][adr3284]") {
    for (const double fps : {60.0, 30.0, 24.0}) {
        Setup s;
        s.playback = "loop"; // it meets each time round, every 2 seconds
        Show play(s, fps);
        Show seek(s, fps);
        Show range(s, fps);
        range.seekTo(1.6); // in the middle of the first
        for (const double at : {1.4, 1.55, 1.9, 3.6, 5.0}) {
            play.playTo(at);
            seek.seekTo(at);
            INFO(fps << " a second, at " << at << ": " << play.hands().size() << " and " << seek.hands().size());
            CHECK(play.log() == seek.log());
            if (at > 1.6) {
                range.playTo(at);
                CHECK(play.log() == range.log());
            }
        }
        CHECK(play.hands().size() == 2);
        // Back into the middle of a contact, past checkpoints, and out again.
        Show early(s, fps);
        early.playTo(1.6);
        REQUIRE(early.hands().size() == 1);
        CHECK(early.hands().front().open());
        seek.seekTo(1.6);
        CHECK(early.log() == seek.log());
        seek.seekTo(5.0);
        CHECK(play.log() == seek.log());
    }
}

TEST_CASE("a planned contact that did not happen says why", "[contact][seq][adr3284]") {
    const auto only = [](const Setup& s) {
        Show show(s);
        show.playTo(3.0);
        const std::vector<Record> hands = show.hands();
        REQUIRE(hands.size() == 1);
        CHECK(hands.front().state == contact::State::AttemptFailed);
        return hands.front();
    };
    Setup apart;
    apart.apart = 0.05;
    const Record far = only(apart);
    CHECK(far.reason == contact::Reason::OutOfReach);
    CHECK(std::abs(far.gap - 0.05f) < 0.001f);
    Setup alone;
    alone.other = false;
    CHECK(only(alone).reason == contact::Reason::NotThere);
    for (const bool there : {true, false}) { // the one who planned it is missing, or both are
        Setup hidden;
        hidden.hidden = true;
        hidden.other = there;
        const Record r = only(hidden);
        CHECK(r.reason == contact::Reason::NotThere);
        CHECK(r.begin == hidden.start + kMeet);
        CHECK(r.end <= hidden.start + kMeet + 0.02);
        CHECK((glm::length(r.point) > 0.1f) == there); // left with the partner
    }
    Setup fitted;
    fitted.adjust = "fit"; // the scene may move the hand after the clip has placed it
    CHECK(only(fitted).reason == contact::Reason::NotMeasured);
    Setup blending;
    blending.blend = 1.5; // still half in what it was doing
    CHECK(only(blending).reason == contact::Reason::NotMeasured);
}

TEST_CASE("a contact in the first frame of a cue is not read from the clip's end", "[contact][seq][adr3284]") {
    for (const char* playback : {"once", "loop"}) {
        Setup s;
        s.meet = 0.004;
        s.blend = 0.0;
        s.playback = playback;
        Show show(s);
        show.playTo(1.0);
        REQUIRE(show.hands().size() == 1);
        CHECK(show.hands().front().reason == contact::Reason::OutOfReach); // they start apart
        CHECK(show.hands().front().speed < 1.0f);                          // and do not fly there from the last pose
    }
}

TEST_CASE("a planned contact is read by a scan and explained by the tools", "[contact][api][tools][seq][adr3284]") {
    for (const bool meets : {true, false}) {
        Setup s;
        s.apart = meets ? 0.0 : 0.05;
        Show play(s);
        play.playTo(3.0);
        Show asked(s);
        api::LocalHost host{asked.engine};
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        auto session = api::Session::create(std::move(o), host);
        REQUIRE(session.has_value());
        (*session)->pump();
        const auto ask = [&](const json& args) {
            auto r = (*session)->call("contact.explain", args);
            INFO((r.error ? r.error->message : r.result.dump()));
            REQUIRE(r.success);
            if (r.result.value("state", std::string{}) == "scanning") {
                REQUIRE((*session)->call("job.wait", json{{"id", r.result.at("job")}, {"timeoutMs", 120000}}).success);
                r = (*session)->call("contact.explain", args);
                REQUIRE(r.success);
            }
            return r.result;
        };
        const json at = ask({{"entity", "one"}, {"part", "right_hand"}, {"at", s.start + kMeet + 0.1}, {"end", 3.0}});
        const json with = ask({{"entity", "one"}, {"target", "two"}, {"end", 3.0}});
        INFO(at.dump(1) << with.dump(1));
        CHECK(at.at("answer") == (meets ? "yes" : "no"));
        CHECK(with.at("answer") == (meets ? "touched" : "attempted"));
        if (!meets) {
            CHECK(at.at("reason") == "out_of_reach");
            CHECK(with.at("detail").get<std::string>().find("5.0 cm") != std::string::npos);
            CHECK(with.contains("suggest"));
        }
        REQUIRE(asked.engine.contactScans()->latest() != nullptr);
        CHECK(asked.engine.contactScans()->latest()->log == play.log());
    }
}

TEST_CASE("a cue cut short cuts its contacts", "[contact][seq][adr3284]") {
    Setup mine;
    mine.cutAt = 1.6;
    Show a(mine);
    a.playTo(3.0);
    REQUIRE(a.hands().size() == 1);
    CHECK(a.hands().front().end == 1.6);
    Setup theirs;
    theirs.otherCutAt = 1.6;
    Show b(theirs);
    b.playTo(3.0);
    REQUIRE(b.hands().size() == 1);
    CHECK(b.hands().front().end == 1.6);
    Setup before;
    before.cutAt = 1.2;
    Show c(before);
    c.playTo(3.0);
    CHECK(c.hands().empty());

    // Another piece is another log, though not a node of the scene has changed.
    a.engine.setSequence(piece(before));
    a.seekTo(3.0);
    CHECK(a.hands().empty());
    CHECK(a.log() == c.log());
}

TEST_CASE("a piece that plans nothing records what it did before", "[contact][seq][adr3284]") {
    Setup s;
    Show with(s);
    s.planned = false;
    Show without(s);
    with.playTo(3.0);
    without.playTo(3.0);
    CHECK(without.hands().empty());
    CHECK(with.log().records().size() == without.log().records().size() + 1);
    CHECK(with.log().path() == without.log().path());
}

TEST_CASE("a cue's contacts: the file, and one that makes no sense", "[seq][adr3284]") {
    const seq::Sequence made = piece({});
    const json saved = made.toJson();
    CHECK(saved["actors"][0]["clips"][0]["contacts"][0]["with"]["joint"] == "hand.r");
    CHECK_FALSE(saved["actors"][1]["clips"][0].contains("contacts"));
    auto again = seq::Sequence::fromJson(saved);
    REQUIRE(again.has_value());
    CHECK(again->toJson() == saved);
    for (const json& bad : {json("x"), json::array({1}), json::array({{{"from", 1.0}, {"to", 0.5}, {"joint", "a"}, {"with", {{"actor", "B"}, {"joint", "b"}}}}}),
                            json::array({{{"from", 1.0}, {"to", 1.5}, {"joint", "a"}}})}) {
        INFO(bad.dump());
        CHECK_FALSE(seq::plannedContactsFromJson(bad).has_value());
        json file = saved;
        file["actors"][0]["clips"][0]["contacts"] = bad;
        test::LogCapture log;
        auto opened = seq::Sequence::fromJson(file); // a load says so and plays on
        REQUIRE(opened.has_value());
        CHECK(opened->actors.front().clips.front().contacts.empty());
    }
}

// ---- a hand on a thing of the scene (ADR-3250) ----

namespace {

// The hand comes from +Z and turns back at `kMeet`; the wall's face is `past` metres past the furthest it goes.
struct Wall {
    double past = 0.0;
    bool visible = true;
    bool moves = false; // it comes along with a key track, and stands where it should at the meeting
    bool there = true;
    json with = {{"node", "wall"}};
    std::string adjust = "final";
};

json wallDoc(const Wall& w) {
    Setup s;
    s.other = false;
    json out = doc(s);
    const glm::vec3 hand = placesOf(stand(Stander{}))[biped::HandR];
    if (w.there) {
        const double z = static_cast<double>(hand.z) + 0.2 + w.past; // 0.4 deep
        out["nodes"].push_back({{"name", "wall"}, {"kind", "procedural"}, {"tags", {"solid"}}, {"visible", w.visible}, {"position", {hand.x, 1.0, z}},
                                {"procedural", {{"source", {{"kind", "box"}, {"size", {4.0, 3.0, 0.4}}}}, {"distribution", {{"kind", "single"}}}}}});
    }
    out["contacts"] = json::parse(R"({"rules": [{"name": "wakes", "when": {"kind": "hand", "with": "object"},
        "do": [{"signal": {"name": "contact.hand"}}, {"pulse": {"parameter": "nodes/{other}/emissiveBoost", "amount": 2, "fade": 0.5}}]}]})");
    return out;
}

seq::Sequence wallPiece(const Wall& w) {
    Setup s;
    s.other = false;
    json saved = piece(s).toJson();
    saved["actors"].erase(1);
    json& cue = saved["actors"][0]["clips"][0];
    cue["adjust"] = w.adjust;
    cue["contacts"][0]["with"] = w.with;
    if (w.moves) {
        const json at = wallDoc(w)["nodes"][1]["position"];
        const double when = s.start + kMeet;
        json keys = json::array();
        for (const double t : {0.0, when, 8.0}) {
            keys.push_back({{"time", t}, {"position", {at[0], at[1], at[2].get<double>() + 0.3 * std::abs(when - t)}}, {"rotation", {0.0, 0.0, 0.0}}, {"interp", "linear"}});
        }
        saved["actors"].push_back({{"id", "W"}, {"node", "wall"}, {"keys", keys}});
    }
    auto made = seq::Sequence::fromJson(saved);
    REQUIRE(made.has_value());
    return *made;
}

struct WallShow : Show {
    explicit WallShow(const Wall& w, double rate = 60.0) : Show(Setup{}, rate) {
        REQUIRE(engine.setCompositionJson(wallDoc(w)).has_value());
        REQUIRE(engine.setSequence(wallPiece(w)).has_value());
        engine.composition()->setContactRecording(true);
    }
    [[nodiscard]] Record hand() {
        const std::vector<Record> all = hands();
        REQUIRE(all.size() == 1);
        return all.front();
    }
};

} // namespace

TEST_CASE("a hand planned for a wall is measured to the wall", "[contact][seq][adr3250]") {
    const double at = 0.5137 + kMeet;
    struct Case {
        double past;
        bool touched;
    };
    for (const Case& c : {Case{0.0, true}, Case{0.05, false}, Case{-0.03, true}, Case{0.5, false}}) {
        for (const double fps : {60.0, 24.0}) {
            Wall w;
            w.past = c.past;
            WallShow show(w, fps);
            show.playTo(3.0);
            const Record r = show.hand();
            INFO(c.past << " at " << fps << ": gap " << r.gap << " " << contact::reasonName(r.reason));
            CHECK(r.begin == at);
            CHECK((r.state == contact::State::Touched) == c.touched);
            CHECK(r.reason == (c.touched ? contact::Reason::None : contact::Reason::OutOfReach));
            CHECK(std::abs(r.gap - c.past) < 2e-3);
            CHECK(r.normal.z < -0.99f);
            CHECK(r.with == contact::With::Object);
            CHECK(r.origin == contact::Origin::Authored);
            CHECK(show.log().name(r.other) == "wall");
            CHECK(r.surface != contact::kNoName);
        }
    }
}

TEST_CASE("a hand on a thing is the same played, sought and scrubbed, also when the thing moves", "[contact][seek][determinism][seq][adr3250]") {
    for (const bool moves : {false, true}) {
        for (const double fps : {60.0, 24.0}) {
            INFO((moves ? "moving" : "still") << " at " << fps);
            Wall w;
            w.moves = moves;
            WallShow play(w, fps);
            WallShow seek(w, fps);
            play.playTo(3.0);
            seek.seekTo(3.0);
            CHECK(play.hand().state == contact::State::Touched);
            CHECK(play.log() == seek.log());
            seek.seekTo(0.5);
            seek.seekTo(3.0);
            CHECK(play.log() == seek.log());
        }
    }
}

TEST_CASE("one place on a thing: the hand may lie beside it, not off it", "[contact][seq][adr3250]") {
    const auto gap = [](json point, json normal) {
        Wall w;
        w.with = {{"node", "wall"}, {"point", std::move(point)}};
        if (!normal.is_null()) {
            w.with["normal"] = std::move(normal);
        }
        WallShow show(w);
        show.playTo(3.0);
        return show.hand();
    };
    const glm::vec3 hand = placesOf(stand(Stander{}))[biped::HandR];
    const double up = hand.y - 1.0;
    CHECK(gap({0.0, up, -0.2}, nullptr).state == contact::State::Touched);
    CHECK(gap({0.05, up, -0.2}, {0.0, 0.0, -1.0}).state == contact::State::Touched);
    CHECK(gap({0.05, up, -0.2}, nullptr).reason == contact::Reason::OutOfReach);
    CHECK(gap({1.0, up, -0.2}, {0.0, 0.0, -1.0}).reason == contact::Reason::OutOfReach);
}

TEST_CASE("a hand on a thing that is not there, or not measurable, says so", "[contact][seq][adr3250]") {
    const auto why = [](const Wall& w) {
        WallShow show(w);
        show.playTo(3.0);
        CHECK(show.hand().state == contact::State::AttemptFailed);
        return show.hand().reason;
    };
    Wall hidden;
    hidden.visible = false;
    CHECK(why(hidden) == contact::Reason::NotThere);
    Wall gone;
    gone.there = false;
    CHECK(why(gone) == contact::Reason::NotThere);
    Wall fitted;
    fitted.adjust = "fit";
    CHECK(why(fitted) == contact::Reason::NotMeasured);
}

TEST_CASE("the wall answers the hand, and only a hand that touched", "[contact][seq][adr3250]") {
    for (const bool touches : {true, false}) {
        Wall w;
        w.past = touches ? 0.0 : 0.2;
        WallShow show(w);
        params::IParameter* const glow = show.engine.params().find("nodes/wall/emissiveBoost");
        REQUIRE(glow != nullptr);
        show.playTo(0.5137 + kMeet - 0.05);
        const float before = glow->finalComponent(0);
        show.playTo(0.5137 + kMeet + 0.05);
        CHECK((glow->finalComponent(0) > before + 0.5f) == touches);
    }
}

TEST_CASE("contact.explain says how far a hand was from a thing", "[contact][api][tools][seq][adr3250]") {
    Wall w;
    w.past = 0.05;
    WallShow asked(w);
    api::LocalHost host{asked.engine};
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
    auto session = api::Session::create(std::move(o), host);
    REQUIRE(session.has_value());
    (*session)->pump();
    const json args{{"entity", "one"}, {"target", "wall"}, {"end", 3.0}};
    auto r = (*session)->call("contact.explain", args);
    REQUIRE(r.success);
    if (r.result.value("state", std::string{}) == "scanning") {
        REQUIRE((*session)->call("job.wait", json{{"id", r.result.at("job")}, {"timeoutMs", 120000}}).success);
        r = (*session)->call("contact.explain", args);
        REQUIRE(r.success);
    }
    INFO(r.result.dump(1));
    CHECK(r.result.at("answer") == "attempted");
    CHECK(r.result.at("reason") == "out_of_reach");
    CHECK(r.result.at("detail").get<std::string>().find("5.0 cm from its surface") != std::string::npos);
    CHECK(r.result.at("suggest").get<std::string>().find("nearer to the hand") != std::string::npos);
}

TEST_CASE("a cue's contact with a thing: the file, and one that makes no sense", "[seq][adr3250]") {
    Wall w;
    w.with = {{"node", "wall"}, {"point", {0.0, 0.5, -0.25}}, {"normal", {0.0, 0.0, -1.0}}, {"instance", 2}};
    const json saved = wallPiece(w).toJson();
    CHECK(saved["actors"][0]["clips"][0]["contacts"][0]["with"] == w.with);
    auto again = seq::Sequence::fromJson(saved);
    REQUIRE(again.has_value());
    CHECK(again->toJson() == saved);
    for (const json& bad : {json{{"node", ""}}, json{{"node", "wall"}, {"actor", "B"}}, json{{"node", "wall"}, {"normal", {0.0, 0.0, 1.0}}},
                            json{{"node", "wall"}, {"point", {0.0, 0.0, 0.0}}, {"normal", {0.0, 0.0, 0.0}}}, json{{"node", "wall"}, {"instance", -1}}}) {
        INFO(bad.dump());
        json list = contactsOf(1.0);
        list[0]["with"] = bad;
        CHECK_FALSE(seq::plannedContactsFromJson(list).has_value());
    }
}
