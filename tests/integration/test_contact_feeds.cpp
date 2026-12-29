// ADR-3256: the hits of `response.*` taken from what touches in the scene. The scene is the clearing with rules, where three walk
// about and each footfall sends "contact.step"; the song is the stem fixture's mix, 120 bpm with a kick every half second.

#include "api/session.hpp"
#include "app/engine.hpp"
#include "core/time.hpp"
#include "scene/composition.hpp"
#include "sonic/response.hpp"
#include "support/contact_answers.hpp"
#include "support/stem_fixture.hpp"
#include "support/temp_dir.hpp"
#include "world/effects/effect_trigger.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <array>
#include <cmath>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr double kFps = 60.0;
constexpr const char* kFill = "lights/fill/intensity";

struct Asked {
    json feeds;          // null: the project has no such block
    bool song = true;
    json reactions;      // of the first walker
    json more = json::object();
};

fs::path project(const std::string& name, const Asked& a) {
    const fs::path dir = testsupport::processTempDir() / ("contact-feeds-" + name);
    fs::create_directories(dir);
    json scene = test::contacts::ruledClearing();
    if (!a.reactions.is_null()) {
        scene["entities"][0]["reactions"] = a.reactions;
    }
    for (json& rule : scene["contacts"]["rules"]) {
        if (rule["name"] == "count") {
            rule["do"] = json::array({{{"signal", {{"name", "contact.step"}}}}});
        }
    }
    std::ofstream(dir / "piece.scene.json") << scene.dump(1);
    json p = {{"format", "avgen-project"},
              {"version", 4},
              {"assets", {{"scene", {{"kind", "composition"}, {"path", "piece.scene.json"}}}}},
              {"parameters", json::object()},
              {"routes", json::array({{{"source", "response.lowEnv"}, {"target", kFill}, {"amount", 5.0},
                                       {"chain", {{"attackMs", 20}, {"decayMs", 300}}}}})}};
    if (a.song) {
        p["assets"]["audio"] = testsupport::requireStemFixture().file("mix.wav").string();
        p["sonic"] = json::object();
    }
    if (!a.feeds.is_null()) {
        p["feeds"] = a.feeds;
    }
    p.update(a.more);
    std::ofstream(dir / "project.json") << p.dump(1);
    return dir / "project.json";
}

struct Show {
    app::Engine engine{app::EngineMode::Offline};
    long long frame = 0;

    explicit Show(const fs::path& file) {
        const auto loaded = engine.loadProject(file);
        INFO((loaded ? std::string{} : loaded.error().message));
        REQUIRE(loaded.has_value());
        engine.setDetailLimits(scene::DetailLimits::offlineDefault());
        engine.setSeekFrameRate(kFps);
    }
    void tick(bool landing = false) {
        FrameTime t;
        t.renderTime = static_cast<double>(frame) / kFps;
        t.deltaTime = frame == 0 || landing ? 0.0 : 1.0 / kFps;
        t.frameIndex = static_cast<std::uint64_t>(frame);
        engine.update(t);
        ++frame;
    }
    void seekTo(long long target) {
        engine.seekSeconds(static_cast<double>(target) / kFps);
        frame = target;
        tick(true);
    }
    [[nodiscard]] double now() const { return static_cast<double>(frame - 1) / kFps; }
    [[nodiscard]] float signal(const std::string& name) {
        const auto id = engine.signals().find(name);
        INFO(name);
        REQUIRE(id.has_value());
        return engine.signals().value(*id);
    }
    [[nodiscard]] float fill() { return engine.params().find(kFill)->finalComponent(0); }
    [[nodiscard]] std::vector<double> steps() {
        std::vector<double> out;
        const auto& sent = engine.composition()->contactSignals(now(), 1.0 / kFps);
        if (const auto it = sent.find("contact.step"); it != sent.end()) {
            for (const auto& e : it->second) {
                out.push_back(e.at);
            }
        }
        return out;
    }
    [[nodiscard]] bool warned(const std::string& what) const {
        const auto& w = engine.projectWarnings();
        return std::any_of(w.begin(), w.end(), [&](const std::string& s) { return s.find(what) != std::string::npos; });
    }
};

const char* const kFollowed[] = {"response.low", "response.lowEnv", "response.onset", "response.onsetEnv"};
const char* const kLevels[] = {"response.bass", "response.level", "response.levelSlow", "response.intensity",
                               "response.sustain", "response.transient", "response.flux", "response.mid", "response.high"};

std::vector<double> rises(const std::vector<float>& env) {
    std::vector<double> out;
    for (std::size_t i = 1; i < env.size(); ++i) {
        if (env[i] > env[i - 1] + 1e-4f) {
            out.push_back(static_cast<double>(i) / kFps);
        }
    }
    return out;
}

} // namespace

TEST_CASE("feeds: a contact rule's signal may feed the hits, and nothing else", "[feeds][contact][adr3256]") {
    const json block = {{"hits", "contact.step"}, {"onset", "contact.landing"}};
    const auto f = audio::Feeds::fromJson(block);
    REQUIRE(f.has_value());
    CHECK(f->hitSource(0) == "contact.step");
    CHECK(f->hitSource(1) == "contact.landing");
    CHECK(f->toJson() == block);
    for (const char* feed : {"beat", "levels", "history", "historySpectrum", "historyOnsets"}) {
        const auto refused = audio::Feeds::fromJson(json{{feed, "contact.step"}});
        INFO(feed);
        REQUIRE_FALSE(refused.has_value());
        CHECK(refused.error().message.find("hits, low and onset only") != std::string::npos);
    }
    CHECK_FALSE(audio::Feeds::fromJson(json{{"hits", "contact."}}).has_value());
}

TEST_CASE("feeds: the music's hits come from the footfalls, and its levels still from the song", "[feeds][contact][adr3238][adr3256]") {
    Show plain(project("plain", {}));
    Show fed(project("fed", {.feeds = {{"hits", "contact.step"}}}));
    Show low(project("low", {.feeds = {{"low", "contact.step"}}}));
    CHECK_FALSE(fed.warned("feeds."));
    std::vector<float> env;
    std::size_t events = 0, mixEvents = 0;
    const char* const registers[] = {"response.onsetLow", "response.onsetMid", "response.onsetHigh"};
    float mixRegisters = 0.0f;
    for (int f = 0; f <= 480; ++f) {
        plain.tick();
        fed.tick();
        low.tick();
        for (const char* level : kLevels) {
            INFO(level << " at frame " << f);
            CHECK(fed.signal(level) == plain.signal(level));
        }
        for (const char* name : registers) { // the song's own hits are gone, not only covered
            INFO(name << " at frame " << f);
            CHECK(fed.signal(name) == 0.0f);
            mixRegisters = std::max(mixRegisters, plain.signal(name));
        }
        CHECK(low.signal("response.lowEnv") == fed.signal("response.lowEnv"));
        CHECK(low.signal("response.onsetEnv") == plain.signal("response.onsetEnv")); // the class that was not named
        env.push_back(fed.signal("response.lowEnv"));
        events += env.size() > 1 && env.back() > env[env.size() - 2] ? 1u : 0u;
        mixEvents += plain.signal("response.lowEnv") != fed.signal("response.lowEnv") ? 1u : 0u;
    }
    const std::vector<double> steps = fed.steps();
    REQUIRE(steps.size() > 8);
    CHECK(events >= 6);
    CHECK(mixEvents > 200);
    CHECK(mixRegisters > 0.0f);
    // It rises where a foot came down one or two frames before, and nowhere else.
    for (const double t : rises(env)) {
        INFO("rises at " << t);
        CHECK(std::any_of(steps.begin(), steps.end(), [&](double s) { return s > t - 2.1 / kFps && s < t; }));
    }
}

TEST_CASE("feeds: hits from contacts are the same after a play and a jump", "[feeds][contact][seek][determinism][adr3256]") {
    // The first walker answers the hits its own feet and the others' make, so where it goes hangs on them, and they on it.
    const fs::path file = project("jump", {.feeds = {{"hits", "contact.step"}},
                                           .reactions = json::array({{{"signal", "response.onsetEnv"}, {"target", "wander/speed"}, {"depth", 1.5}}})});
    struct Seen {
        std::vector<float> values;
        std::vector<double> steps, triggers;
        glm::vec3 at{0.0f};
        bool operator==(const Seen&) const = default;
    };
    const auto look = [](Show& s) {
        Seen out;
        for (const char* name : kFollowed) {
            out.values.push_back(s.signal(name));
        }
        out.values.push_back(s.fill());
        out.steps = s.steps();
        world::Trigger onHit;
        onHit.source = world::TriggerSource::Signal;
        onHit.name = "response.low";
        onHit.threshold = 0.0f;
        out.triggers.assign(4, -1.0);
        out.triggers.resize(s.engine.triggerClock().lastTriggers(onHit, {}, s.now(), out.triggers));
        out.at = s.engine.composition()->nodeWorldTransform(*s.engine.composition()->findNode("ash")).position;
        return out;
    };
    Show play(file);
    std::map<long long, Seen> played;
    float most = 0.0f;
    for (int f = 0; f <= 480; ++f) {
        play.tick();
        played[f] = look(play);
        most = std::max(most, play.fill());
    }
    CHECK(most > 0.5f);
    CHECK(played[480].triggers.size() == 4);
    { // the loop is one: without the feed the walker goes elsewhere
        Show other(project("no-loop", {.reactions = json::array({{{"signal", "response.onsetEnv"}, {"target", "wander/speed"}, {"depth", 1.5}}})}));
        for (int f = 0; f <= 480; ++f) {
            other.tick();
        }
        CHECK(glm::length(look(other).at - played[480].at) > 0.05f);
    }
    Show scrub(file);
    for (const long long to : {300LL, 90LL, 91LL, 479LL, 0LL, 211LL}) {
        scrub.seekTo(to);
        for (int i = 0; i < 30 && scrub.frame <= 481; ++i) {
            const long long at = scrub.frame - 1;
            const Seen now = look(scrub);
            const Seen& then = played.at(at);
            INFO("jumped to " << to << ", at frame " << at);
            CHECK(now.values == then.values);
            CHECK(now.steps == then.steps);
            CHECK(now.triggers == then.triggers);
            CHECK(now.at == then.at);
            if (scrub.frame > 480) {
                break;
            }
            scrub.tick();
        }
    }
}

TEST_CASE("feeds: the performer's controls shape hits from contacts, and no song is needed", "[feeds][contact][sonic][adr3256]") {
    const json feeds = {{"hits", "contact.step"}};
    Show usual(project("usual", {.feeds = feeds, .song = false}));
    Show less(project("less", {.feeds = feeds, .song = false}));
    REQUIRE(usual.engine.params().find("sonic/response/sensitivity") == nullptr); // there are no controls without a song
    std::vector<float> env;
    for (int f = 0; f <= 300; ++f) {
        usual.tick();
        env.push_back(usual.signal("response.lowEnv"));
    }
    CHECK(rises(env).size() >= 3);
    // Taken away, nothing of the last hit is left standing.
    while (less.signal("response.lowEnv") < 0.2f) {
        REQUIRE(less.frame < 600);
        less.tick();
    }
    less.engine.setFeeds({});
    less.tick();
    CHECK(less.signal("response.lowEnv") == 0.0f);

    Show song(project("song", {.feeds = feeds}));
    Show off(project("off", {.feeds = feeds, .more = {{"parameters", {{"sonic/response/transient", 0.0}}}}}));
    Show slow(project("slow", {.feeds = feeds, .more = {{"parameters", {{"sonic/response/release", 4.0}}}}}));
    float a = 0.0f, b = 0.0f, c = 0.0f;
    for (int f = 0; f <= 300; ++f) {
        song.tick();
        off.tick();
        slow.tick();
        a += song.signal("response.lowEnv");
        b += off.signal("response.lowEnv");
        c += slow.signal("response.lowEnv");
    }
    CHECK(a > 1.0f);
    CHECK(b == 0.0f);
    CHECK(c > 1.5f * a);

    sonic::ResponseControls control;
    control.sensitivity = 0.25f;
    CHECK(sonic::shapeHit(0.2f, control) == 0.0f); // the weakest are dropped
    CHECK(sonic::shapeHit(0.5f, control) > 0.0f);
}

TEST_CASE("feeds: a contact signal that no rule sends is said and the mix feeds on", "[feeds][contact][adr3256]") {
    Show plain(project("plain2", {}));
    Show typo(project("typo", {.feeds = {{"hits", "contact.stepp"}}}));
    CHECK(typo.warned("no contact rule of this scene sends the signal 'contact.stepp'"));
    for (int f = 0; f <= 180; ++f) {
        plain.tick();
        typo.tick();
        for (const char* name : kFollowed) {
            CHECK(typo.signal(name) == plain.signal(name));
        }
    }
}

TEST_CASE("feeds: an agent sets a contact feed, and it follows the rules as they are edited", "[feeds][contact][api][adr3256]") {
    Show show(project("tool", {.song = false}));
    api::LocalHost host{show.engine};
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
    auto made = api::Session::create(std::move(o), host);
    REQUIRE(made.has_value());
    (*made)->pump();
    const auto call = [&](const std::string& tool, const json& args) { return (*made)->call(tool, args); };

    const auto wrong = call("audio.set_feeds", {{"hits", "contact.landing"}});
    REQUIRE_FALSE(wrong.success);
    CHECK(wrong.error->message.find("sent now: contact.step") != std::string::npos);
    CHECK_FALSE(call("audio.set_feeds", {{"levels", "contact.step"}}).success);
    CHECK(show.engine.feeds().empty());

    REQUIRE(call("audio.set_feeds", {{"hits", "contact.step"}}).success);
    CHECK(show.engine.feeds().hits == "contact.step");
    CHECK(show.engine.feedState("contact.step").active);
    const auto hits = [&] {
        std::vector<float> env;
        show.engine.stop();
        show.seekTo(0);
        while (show.frame <= 300) {
            show.tick();
            env.push_back(show.signal("response.lowEnv"));
        }
        return rises(env).size();
    };
    CHECK(hits() >= 3);
    REQUIRE(call("contact.set_rule", {{"name", "count"}, {"remove", true}}).success);
    CHECK_FALSE(show.engine.feedState("contact.step").active);
    CHECK(hits() == 0);
    REQUIRE(call("contact.set_rule", {{"name", "again"}, {"when", {{"kind", "foot"}}}, {"do", json::array({{{"signal", {{"name", "contact.step"}}}}})}}).success);
    CHECK(hits() >= 3);
}

TEST_CASE("a contact's signal sets off an envelope and changes the scene's state, once each", "[feeds][contact][sources][adr3238][adr3256]") {
    const json told = json::parse(R"({
        "sources": [{"kind": "envelope", "name": "tread", "settings": {"trigger": "contact.step"}},
                    {"kind": "random", "name": "tally", "settings": {"trigger": "contact.step"}}],
        "presets": [{"name": "one", "values": {}}, {"name": "two", "values": {}}],
        "states": {"initial": "One", "states": [
            {"name": "One", "preset": "one", "transition": {"seconds": 0.0}, "triggers": [{"kind": "signal", "signal": "contact.step", "threshold": 0.001, "from": "Two"}]},
            {"name": "Two", "preset": "two", "transition": {"seconds": 0.0}, "triggers": [{"kind": "signal", "signal": "contact.step", "threshold": 0.001, "from": "One"}]}]}})");
    Show show(project("states", {.song = false, .more = told}));
    float most = 0.0f;
    while (show.steps().empty()) {
        REQUIRE(show.frame < 600);
        show.tick();
    }
    for (int i = 0; i < 6; ++i) {
        show.tick();
        most = std::max(most, show.signal("env.tread"));
    }
    CHECK(most > 0.3f);
    // The frame a step is heard in, drawn again as a paused window does, does not count it again. A state needs the signal to have been away
    // before it comes again, so a play hears steps on two neighbouring frames as one: the frame between such a pair is not drawn again here.
    std::vector<int> turned[2];
    std::vector<float> tally[2]; // a new value for every step told
    std::set<int> heard;
    for (const bool again : {false, true}) {
        Show one(project(again ? "states4" : "states1", {.song = false, .more = told}));
        float was = 0.0f;
        for (int f = 0; f < 300; ++f) {
            one.tick();
            tally[again].push_back(one.signal("random.tally"));
            if (const float is = one.signal("state.index"); is != was) {
                turned[again].push_back(f);
                was = is;
            }
            if (again && !(heard.contains(f) && heard.contains(f + 1))) {
                --one.frame;
                one.tick(true);
            }
        }
        for (const double at : one.steps()) {
            heard.insert(static_cast<int>(std::ceil(at * kFps - 1e-6)) + 1); // touched in the step to that frame, told on the next
        }
    }
    CHECK(std::set<float>(tally[0].begin(), tally[0].end()).size() > 5);
    CHECK(tally[1] == tally[0]);
    INFO("changed at " << json(turned[0]).dump() << " and, drawn twice, at " << json(turned[1]).dump() << "; heard at " << json(heard).dump());
    CHECK(turned[0].size() >= 2);
    REQUIRE(turned[1].size() == turned[0].size());
    for (std::size_t i = 0; i < turned[0].size(); ++i) {
        CHECK(std::abs(turned[1][i] - turned[0][i]) <= 1); // the index is said a frame after the change, or by the drawing in between
    }
    // A jump counts every step up to where it lands.
    std::map<long long, std::array<float, 3>> played;
    Show play(project("states2", {.more = told}));
    for (int f = 0; f <= 420; ++f) {
        play.tick();
        played[f] = {play.signal("state.index"), play.signal("env.tread"), play.signal("random.tally")};
    }
    std::set<float> seen;
    for (const auto& [f, was] : played) {
        seen.insert(was[0]);
    }
    CHECK(seen.size() == 2);
    Show scrub(project("states3", {.more = told}));
    for (const long long to : {400LL, 133LL, 262LL, 200LL}) {
        scrub.seekTo(to);
        for (int i = 0; i < 15; ++i) {
            INFO("jumped to " << to << ", at frame " << scrub.frame - 1);
            CHECK(scrub.signal("state.index") == played.at(scrub.frame - 1)[0]);
            CHECK(std::abs(scrub.signal("env.tread") - played.at(scrub.frame - 1)[1]) < 1e-5f);
            CHECK(scrub.signal("random.tally") == played.at(scrub.frame - 1)[2]);
            scrub.tick();
        }
    }
}
