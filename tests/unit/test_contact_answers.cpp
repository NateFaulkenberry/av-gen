// What a scene does about its contacts (ADR-3238, ADR-3239): the same answers however a second is reached, by characters
// and by crowds, in what is drawn, in signals and in parameters; and never any change to the contacts themselves.

#include "app/engine.hpp"
#include "contact/recorder.hpp"
#include "contact/rules.hpp"
#include "core/time.hpp"
#include "scene/composition.hpp"
#include "support/contact_answers.hpp"
#include "world/effects/effect_trigger.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path written(const json& doc, const char* name) {
    const fs::path file = test::contacts::scratch() / (std::string(name) + ".scene.json");
    std::ofstream(file) << doc.dump(1);
    return file;
}

struct Show {
    app::Engine engine{app::EngineMode::Offline};
    long long frame = 0;

    explicit Show(const fs::path& scene) {
        const auto loaded = engine.loadFile(scene);
        INFO((loaded ? std::string{} : loaded.error().message));
        REQUIRE(loaded.has_value());
        engine.setDetailLimits(scene::DetailLimits::offlineDefault());
    }
    void tick(bool landing = false) {
        FrameTime t;
        t.renderTime = static_cast<double>(frame) / 60.0;
        t.deltaTime = frame == 0 || landing ? 0.0 : 1.0 / 60.0;
        t.frameIndex = static_cast<std::uint64_t>(frame);
        engine.update(t);
        ++frame;
    }
    void playThrough(long long last) {
        while (frame <= last) {
            tick();
        }
    }
    void seekTo(long long target) {
        engine.seekSeconds(static_cast<double>(target) / 60.0);
        frame = target;
        tick(true);
    }
    [[nodiscard]] scene::Composition& comp() { return *engine.composition(); }
    [[nodiscard]] float value(const char* path) {
        const params::IParameter* p = engine.params().find(path);
        REQUIRE(p != nullptr);
        return p->finalComponent(0);
    }
    // Everything the answers of the frame are drawn from, exactly.
    [[nodiscard]] std::string drawn() {
        std::ostringstream out;
        out << std::hexfloat;
        const auto put = [&](const glm::vec3& v) { out << v.x << ',' << v.y << ',' << v.z << ' '; };
        const scene::ContactAnswers& a = comp().scene().answers;
        for (const scene::ContactGlow& g : a.glows) {
            out << "\nglow ";
            put(g.at);
            put(g.radiance);
            out << g.radius;
        }
        for (const scene::ContactBurst& b : a.bursts) {
            out << "\nburst ";
            put(b.at);
            put(b.normal);
            put(b.along);
            put(b.color);
            out << b.count << ' ' << b.age << ' ' << b.seed;
        }
        for (const scene::WaterContact& r : a.ripples) {
            out << "\nripple ";
            put(r.position);
            out << r.radius << ' ' << r.strength << ' ' << r.age;
        }
        return out.str();
    }
};

void route(Show& show) {
    params::ModRoute r;
    r.source = "contact.step";
    r.target = "lights/key/intensity";
    r.amount = 2.0f;
    r.chain.envelope = params::EnvelopeMode::PeakHold;
    r.chain.envelopeHoldMs = 50.0f;
    r.chain.envelopeFallPerSecond = 1.5f;
    show.engine.modulator().addRoute(r);
    show.engine.rebind();
}

} // namespace

TEST_CASE("what answers a contact is the same after a play, a scrub and a render from part-way",
          "[contact][seek][determinism][adr3238]") {
    const fs::path file = written(test::contacts::ruledClearing(), "ruled");
    Show play(file);
    route(play);
    struct Seen {
        std::string drawn;
        float key = 0.0f, fill = 0.0f;
        std::map<std::string, std::vector<double>> sent;
        std::vector<double> triggers; // the last four an effect started by the signal has
    };
    std::map<long long, Seen> played;
    std::size_t glows = 0, bursts = 0, ripples = 0, pulsed = 0, routed = 0;
    const auto look = [](Show& show) {
        Seen s{show.drawn(), show.value("lights/key/intensity"), show.value("lights/fill/intensity"), {}, std::vector<double>(4, -1.0)};
        world::Trigger onStep;
        onStep.source = world::TriggerSource::Signal;
        onStep.name = "contact.step";
        onStep.threshold = 0.0f; // what a file that leaves it out means
        s.triggers.resize(show.engine.triggerClock().lastTriggers(onStep, {}, static_cast<double>(show.frame - 1) / 60.0, s.triggers));
        for (const auto& [name, list] : show.comp().contactSignals(static_cast<double>(show.frame - 1) / 60.0, 1.0 / 60.0)) {
            for (const auto& e : list) {
                s.sent[name].push_back(e.at);
            }
        }
        return s;
    };
    for (int f = 0; f <= 600; ++f) {
        play.tick();
        const scene::ContactAnswers& a = play.comp().scene().answers;
        glows += a.glows.size();
        bursts += a.bursts.size();
        ripples += a.ripples.size();
        played[f] = look(play);
        pulsed += played[f].fill > 0.01f ? 1u : 0u;
        routed += played[f].key > 1.01f ? 1u : 0u;
    }
    CHECK(glows > 100);
    CHECK(bursts > 100);
    CHECK(ripples > 50);
    CHECK(pulsed > 50);
    CHECK(routed > 50);
    CHECK(played[600].triggers.size() == 4);
    CHECK(played[600].sent.at("contact.step").size() > 10);

    Show scrub(file);
    route(scrub);
    const auto same = [&](Show& show) {
        const long long at = show.frame - 1;
        const Seen now = look(show);
        const Seen& then = played.at(at);
        INFO("frame " << at);
        CHECK(now.drawn == then.drawn);
        CHECK(now.fill == then.fill);
        CHECK(now.key == then.key);
        CHECK(now.sent == then.sent);
        CHECK(now.triggers == then.triggers);
    };
    for (const long long to : {400LL, 90LL, 91LL, 599LL, 0LL, 317LL}) {
        scrub.seekTo(to);
        same(scrub);
        for (int i = 0; i < 40 && scrub.frame <= 600; ++i) {
            scrub.tick();
            same(scrub);
        }
    }
}

TEST_CASE("no setting of the answers changes a contact", "[contact][determinism][adr3238]") {
    json doc = test::contacts::ruledClearing();
    Show usual(written(doc, "usual"));
    doc["contacts"]["budgets"] = {{"glow", {{"featured", 1}, {"crowd", 0}}}, {"burst", {{"featured", 0}}}, {"ripple", {{"featured", 0}}}};
    doc["contacts"]["crowd"] = {"b*"};
    Show little(written(doc, "little"));
    doc.erase("contacts");
    Show none(written(doc, "none"));
    none.comp().setContactRecording(true);
    std::size_t most = 0, few = 0;
    for (int f = 0; f <= 400; ++f) {
        usual.tick();
        little.tick();
        none.tick();
        most = std::max(most, usual.comp().scene().answers.glows.size());
        few = std::max(few, little.comp().scene().answers.glows.size());
        CHECK(none.drawn().empty());
    }
    CHECK(most > 3);
    CHECK(few == 1); // ash's or cedar's, and none for the one who counts as a crowd
    CHECK(usual.comp().contacts()->log() == little.comp().contacts()->log());
    // A surface the scene names for itself is all that differs from no rules: who touched what, where and when is the same.
    const auto& a = usual.comp().contacts()->log();
    const auto& b = none.comp().contacts()->log();
    REQUIRE(a.records().size() == b.records().size());
    for (std::size_t i = 0; i < a.records().size(); ++i) {
        CHECK(a.idOf(a.records()[i]) == b.idOf(b.records()[i]));
        CHECK(a.records()[i].begin == b.records()[i].begin);
        CHECK(a.records()[i].point == b.records()[i].point);
    }
}

TEST_CASE("the contacts block goes into a scene file and comes back", "[contact][adr3238]") {
    const json doc = test::contacts::ruledClearing();
    Show show(written(doc, "saved"));
    const json saved = show.comp().toJson();
    REQUIRE(saved.contains("contacts"));
    CHECK(*contact::rulesFromJson(saved.at("contacts")) == *contact::rulesFromJson(doc.at("contacts")));
    json bad = doc;
    bad["contacts"]["rules"][0]["do"] = {{{"shine", json::object()}}};
    app::Engine engine(app::EngineMode::Offline);
    const auto refused = engine.loadFile(written(bad, "bad"));
    REQUIRE_FALSE(refused.has_value());
    CHECK(refused.error().message.find("'shine' is not a response") != std::string::npos);
    json plain = doc;
    plain.erase("contacts");
    Show without(written(plain, "plain"));
    CHECK_FALSE(without.comp().toJson().contains("contacts"));
}

TEST_CASE("a crowd's feet are answered the same after a play and a scrub", "[contact][crowd][seek][determinism][adr3239]") {
    const fs::path lab = fs::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "labs" / "crowd" / "e03-bottleneck.scene.json";
    if (!fs::is_regular_file(fs::path(AVGEN_SOURCE_DIR) / "assets" / "imported" / "alien.gltf")) {
        SKIP("the crowd lab's model is not here");
    }
    json doc = json::parse(std::ifstream(lab));
    doc["contacts"] = {{"rules", {{{"name", "trail"}, {"when", {{"kind", "foot"}}},
                                   {"do", {{{"glow", {{"fade", 3.0}}}}, {{"signal", {{"name", "contact.tread"}}}}}}}}}};
    for (json& n : doc["nodes"]) {
        if (n.contains("asset")) {
            n["asset"] = (lab.parent_path() / n.at("asset").get<std::string>()).lexically_normal().string();
        }
    }
    const fs::path file = written(doc, "crowd");
    Show play(file);
    std::map<long long, std::string> played;
    std::map<long long, std::size_t> sent;
    std::size_t most = 0;
    const auto count = [](Show& s) {
        const auto& all = s.comp().contactSignals(static_cast<double>(s.frame - 1) / 60.0, 1.0 / 60.0);
        const auto it = all.find("contact.tread");
        return it != all.end() ? it->second.size() : 0;
    };
    for (int f = 0; f <= 300; ++f) {
        play.tick();
        played[f] = play.drawn();
        sent[f] = count(play);
        most = std::max(most, play.comp().scene().answers.glows.size());
    }
    CHECK(most > 100);
    CHECK(sent[300] > 300);
    Show scrub(file);
    for (const long long to : {200LL, 40LL, 300LL, 0LL, 111LL}) {
        scrub.seekTo(to);
        INFO("frame " << to);
        CHECK(scrub.drawn() == played[to]);
        CHECK(count(scrub) == sent[to]);
        for (int i = 0; i < 20 && scrub.frame <= 300; ++i) {
            scrub.tick();
            CHECK(scrub.drawn() == played[scrub.frame - 1]);
        }
    }
}
