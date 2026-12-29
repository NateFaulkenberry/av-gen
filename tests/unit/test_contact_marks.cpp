// The marks contacts leave (ADR-3246): the same prints however a second is reached, the oldest fading as newer ones take
// their places, and a crowd that wears the ground instead of filling it with prints.

#include "app/engine.hpp"
#include "contact/marks.hpp"
#include "contact/plant_lean.hpp"
#include "core/time.hpp"
#include "scene/composition.hpp"
#include "support/contact_answers.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>

using namespace avgen;
using namespace avgen::contact;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

RuleSet rulesOf(const json& mark, const json& budget = json::object()) {
    json j{{"rules", {{{"name", "prints"}, {"when", {{"surface", "snow"}}}, {"do", {{{"mark", mark}}}}}}}};
    if (!budget.empty()) {
        j["budgets"]["mark"] = budget;
    }
    auto rules = rulesFromJson(j);
    INFO((rules ? std::string{} : rules.error().message));
    REQUIRE(rules.has_value());
    return *rules;
}

Cause foot(double at, glm::vec3 point, bool crowd = false) {
    Cause c;
    c.at = at;
    c.intensity = 0.5f;
    c.point = point;
    c.entity = "visitor";
    c.surface = "snow";
    c.size = 1.8f;
    c.crowd = crowd;
    return c;
}

struct Made {
    RuleSet rules;
    Responder responder;
    Marks marks;
    explicit Made(RuleSet r) : rules(std::move(r)) { responder.set(rules, {}); }
    [[nodiscard]] std::vector<MarkNow> at(double now) const {
        std::vector<MarkNow> out;
        marks.at(now, rules, out);
        return out;
    }
};

float sum(const std::vector<MarkNow>& marks) {
    float all = 0.0f;
    for (const MarkNow& m : marks) {
        all += m.depth;
    }
    return all;
}

json snowClearing() {
    json doc = test::contacts::clearing();
    doc["contacts"] = json::parse(R"json({"rules": [
        {"name": "prints", "when": {"kind": "foot", "with": "ground"}, "do": [{"mark": {"depth": 0.05, "rim": 0.01, "wet": 0.5, "dries": 3}}]},
        {"name": "short", "when": {"kind": "foot"}, "do": [{"mark": {"glow": 2, "seconds": 2, "dims": 1.5}}]},
        {"name": "trail", "do": [{"mark": {"shape": "trail", "depth": 0.02}}]},
        {"name": "dent", "when": {"kind": ["landing", "object"]}, "do": [{"mark": {"depth": 0.1}}]}]})json");
    return doc;
}

struct Show {
    app::Engine engine{app::EngineMode::Offline};
    long long frame = 0;
    double fps;
    explicit Show(const fs::path& scene, int pictures = 60) : fps(pictures) {
        const auto loaded = engine.loadFile(scene);
        INFO((loaded ? std::string{} : loaded.error().message));
        REQUIRE(loaded.has_value());
        engine.setDetailLimits(scene::DetailLimits::offlineDefault());
    }
    void tick(bool landing = false) {
        FrameTime t;
        t.renderTime = static_cast<double>(frame) / fps;
        t.deltaTime = frame == 0 || landing ? 0.0 : 1.0 / fps;
        t.frameIndex = static_cast<std::uint64_t>(frame);
        engine.update(t);
        ++frame;
    }
    void seekTo(long long target) {
        engine.seekSeconds(static_cast<double>(target) / fps);
        frame = target;
        tick(true);
    }
    [[nodiscard]] std::vector<float> drawn() {
        std::vector<float> out;
        for (const scene::ContactMark& m : engine.composition()->scene().answers.marks) {
            out.insert(out.end(), {m.at.x, m.at.y, m.at.z, m.normal.x, m.normal.y, m.normal.z, m.along.x, m.along.y, m.length, m.width, m.depth,
                                   m.rim, m.wet, m.stain, m.glow, static_cast<float>(m.shape)});
        }
        return out;
    }
};

fs::path written(const json& doc, const char* name) {
    const fs::path file = test::contacts::scratch() / (std::string(name) + ".scene.json");
    std::ofstream(file) << doc.dump(1);
    return file;
}

} // namespace

TEST_CASE("marks are the same after a play, a scrub back past where they were made, and a scrub on", "[contact][seek][determinism][adr3246]") {
    const fs::path file = written(snowClearing(), "marked");
    Show play(file);
    std::map<long long, std::vector<float>> played;
    std::array<std::size_t, 5> shapes{};
    for (int f = 0; f <= 600; ++f) {
        play.tick();
        played[f] = play.drawn();
        for (const scene::ContactMark& m : play.engine.composition()->scene().answers.marks) {
            ++shapes[m.shape];
        }
    }
    CHECK(shapes[static_cast<std::size_t>(MarkShape::Foot)] > 1000);
    CHECK(shapes[static_cast<std::size_t>(MarkShape::Trail)] > 1000);
    CHECK(played[600].size() > played[300].size()); // they stay
    Show scrub(file);
    for (const long long to : {400LL, 90LL, 91LL, 599LL, 0LL, 317LL}) {
        scrub.seekTo(to);
        INFO("frame " << to);
        CHECK(scrub.drawn() == played.at(to));
        for (int i = 0; i < 40 && scrub.frame <= 600; ++i) {
            scrub.tick();
            CHECK(scrub.drawn() == played.at(scrub.frame - 1));
        }
    }
}

TEST_CASE("a mark lasts the whole piece unless it is told how long, and dries and dims in its own time", "[contact][adr3246]") {
    Made whole(rulesOf({{"depth", 0.05}, {"wet", 1.0}, {"glow", 2.0}, {"dries", 10}, {"dims", 5}}));
    whole.marks.add(foot(1.0, {}), whole.responder);
    CHECK(whole.at(0.99).empty());
    const auto soon = whole.at(1.5);
    REQUIRE(soon.size() == 1);
    CHECK(soon[0].wet > 0.8f);
    CHECK(soon[0].glow > 1.0f);
    const auto late = whole.at(3000.0);
    REQUIRE(late.size() == 1);
    CHECK(late[0].depth == soon[0].depth);
    CHECK(late[0].wet == 0.0f);
    CHECK(late[0].glow == 0.0f);
    Made brief(rulesOf({{"seconds", 8}}));
    brief.marks.add(foot(1.0, {}), brief.responder);
    CHECK(brief.at(6.0).size() == 1);
    CHECK(brief.at(9.0).empty());
}

TEST_CASE("when there is no room the oldest mark fades and never goes at once", "[contact][adr3246]") {
    for (const int most : {3, 12, 200}) {
        Made made(rulesOf({{"depth", 0.05}}, {{"featured", most}, {"crowd", 0}}));
        for (int i = 0; i < 3 * most; ++i) {
            made.marks.add(foot(0.5 * i, {static_cast<float>(i), 0.0f, 0.0f}), made.responder);
        }
        std::map<float, float> before;
        float fastest = 0.0f;
        for (double t = 0.0; t < 1.5 * most + 3.0; t += 1.0 / 60.0) {
            std::map<float, float> now;
            for (const MarkNow& m : made.at(t)) {
                now[m.mark->point.x] = m.depth / m.mark->depth;
            }
            for (const auto& [x, was] : before) {
                const auto it = now.find(x);
                fastest = std::max(fastest, was - (it != now.end() ? it->second : 0.0f));
            }
            CHECK(now.size() <= static_cast<std::size_t>(most) + 3);
            before = std::move(now);
        }
        INFO("room for " << most << ", the most one lost in a frame " << fastest);
        CHECK(fastest < 0.06f); // a quarter of a second at the least from whole to nothing
    }
}

TEST_CASE("a crowd wears the ground, and what it leaves does not grow with how long it walks", "[contact][crowd][adr3246]") {
    Made made(rulesOf({{"depth", 0.05}}, {{"featured", 8192}, {"crowd", 400}}));
    // Two hundred people, two steps a second, up and down one path twenty metres long and two wide, for four minutes.
    std::uint32_t seed = 1;
    const auto random = [&] {
        seed = seed * 1664525u + 1013904223u;
        return static_cast<float>(seed >> 8) / 16777216.0f;
    };
    std::vector<float> depths;
    for (int i = 0; i < 96000; ++i) {
        made.marks.add(foot(i / 400.0, {20.0f * random(), 0.0f, 2.0f * random()}, true), made.responder);
        if (i == 8000) {
            depths.push_back(sum(made.at(20.0)));
        }
    }
    const auto late = made.at(240.0);
    CHECK(late.size() <= 400);
    CHECK(sum(late) >= depths.front());
    const std::size_t worn = static_cast<std::size_t>(std::count_if(late.begin(), late.end(), [](const MarkNow& m) { return m.mark->shape == MarkShape::Worn; }));
    CHECK(worn > 80); // the whole path
    CHECK(worn < 140);
    // Worn all the way down, and nowhere beside the path.
    for (const MarkNow& m : late) {
        if (m.mark->shape == MarkShape::Worn) {
            CHECK(m.depth == Catch::Approx(m.mark->depth));
            CHECK((m.mark->point.z >= 0.0f && m.mark->point.z <= 2.0f));
        }
    }
    // A single passer-by wears nothing.
    Made one(rulesOf({{"depth", 0.05}}));
    one.marks.add(foot(1.0, {}, true), one.responder);
    CHECK(one.at(2.0).size() == 1);
}

TEST_CASE("what a crowd's prints leave behind takes over as they make room, and not before", "[contact][crowd][adr3246]") {
    Made made(rulesOf({{"depth", 0.05}, {"rim", 0.01}}, {{"featured", 64}, {"crowd", 80}})); // its twenty newest prints
    for (int i = 0; i < 5; ++i) {
        made.marks.add(foot(1.0 + 0.1 * i, {0.1f * static_cast<float>(i), 0.0f, 0.3f}, true), made.responder);
    }
    for (int i = 0; i < 40; ++i) { // the rest of them, further on, and on fewer places than there is room for
        made.marks.add(foot(5.0 + 0.5 * i, {20.0f + 2.0f * static_cast<float>(i), 0.0f, 0.3f}, true), made.responder);
    }
    float before = 0.0f;
    float whole = 5.0f; // of the five
    for (double t = 5.0; t < 40.0; t += 1.0 / 60.0) {
        float prints = 0.0f, covered = 0.0f;
        for (const MarkNow& m : made.at(t)) {
            if (m.mark->point.x > 5.0f) {
                continue;
            }
            if (m.mark->shape == MarkShape::Worn) {
                covered = std::max(covered, m.trodden);
                CHECK(m.depth == Catch::Approx(0.05f * 1.0f).epsilon(0.31)); // as deep as a print, however few there were
            } else {
                prints += m.depth / m.mark->depth;
            }
        }
        CHECK(covered >= before - 1e-6f);
        CHECK(covered - before < 0.05f);
        if (prints > 4.999f) {
            CHECK(covered == 0.0f);
        }
        if (prints < whole - 1e-4f) {
            CHECK(covered > 0.0f);
        }
        before = covered;
        whole = std::min(whole, prints);
    }
    CHECK(whole == 0.0f);
    CHECK(before == Catch::Approx(contact::Marks::kCovered[1]));
}

// Hidden: a reading, not a check.
TEST_CASE("what a whole piece of marks costs to look back over", "[.][mark-cost]") {
    const auto timed = [](const auto& f) {
        const auto from = std::chrono::steady_clock::now();
        f();
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
    };
    for (const bool crowd : {false, true}) {
        Made made(rulesOf({{"depth", 0.05}, {"wet", 0.5}}));
        const int steps = crowd ? 96000 : 16000; // two hundred people, or thirty leads, for four minutes
        std::vector<Cause> causes;
        for (int i = 0; i < steps; ++i) {
            causes.push_back(foot(240.0 * i / steps, {std::fmod(static_cast<float>(i) * 0.7549f, 60.0f), 0.0f, std::fmod(static_cast<float>(i) * 0.5698f, 60.0f)}, crowd));
        }
        const double all = timed([&] {
            for (const Cause& c : causes) {
                made.marks.add(c, made.responder);
            }
        });
        std::vector<MarkNow> out;
        std::vector<double> frames;
        for (int i = 0; i < 101; ++i) {
            frames.push_back(timed([&] { made.marks.at(240.0 + i / 60.0, made.rules, out); }));
        }
        std::sort(frames.begin(), frames.end());
        std::cout << (crowd ? "crowd: " : "leads: ") << steps << " steps, " << out.size() << " marks shown; all of it after a seek " << all
                  << " ms, a frame " << frames[50] << " ms, a step " << 1000.0 * all / steps << " us\n";
    }
}

TEST_CASE("grass that was trodden stays down behind a walker, the same after a scrub", "[contact][seek][determinism][adr3246]") {
    json doc = test::contacts::clearing();
    doc["camera"] = {{"mode", 1}, {"position", {0.0, 2.4, 9.0}}, {"target", {0.0, 0.4, 0.0}}, {"fov", 45.0}, {"orbitSpeed", 0.0}};
    doc["contacts"] = json::parse(R"json({"rules": [{"name": "trodden", "do": [{"mark": {"shape": "trail", "depth": 0, "flatten": 0.8}}]}]})json");
    const fs::path file = written(doc, "trodden");
    const auto pressed = [](Show& show) {
        const scene::Scene& scene = show.engine.composition()->scene();
        std::vector<float> out;
        std::size_t behind = 0;
        for (const contact::Press& p : scene.presses.now) {
            out.insert(out.end(), {p.at.x, p.at.y, p.along.x, p.along.y, p.radius, p.amount});
            bool alone = true;
            for (const char* name : {"ash", "birch", "cedar"}) {
                const scene::CompositionNode* node = show.engine.composition()->findNode(name);
                REQUIRE(node != nullptr);
                const glm::vec3 at = show.engine.composition()->nodeWorldTransform(*node).position;
                alone = alone && glm::length(glm::vec2(at.x, at.z) - p.at) > 1.5f;
            }
            behind += alone && p.amount > 0.7f ? 1u : 0u;
        }
        return std::pair{out, behind};
    };
    Show play(file);
    std::map<long long, std::vector<float>> played;
    for (int f = 0; f <= 600; ++f) {
        play.tick();
        played[f] = pressed(play).first;
    }
    CHECK(pressed(play).second > 5); // where nobody is any more
    Show scrub(file);
    for (const long long to : {500LL, 120LL, 600LL}) {
        scrub.seekTo(to);
        INFO("frame " << to);
        CHECK(pressed(scrub).first == played.at(to));
    }
}

TEST_CASE("grass goes down before a walker smoothly, and not by steps", "[contact][press][adr3262]") {
    json doc = test::contacts::clearing(); // and one alone in it, going straight ahead
    const auto others = [](const json& n) { return n["name"] == "birch" || n["name"] == "cedar"; };
    for (const char* list : {"nodes", "entities"}) {
        json kept = json::array();
        for (const json& n : doc[list]) {
            if (!others(n)) {
                kept.push_back(n);
            }
        }
        doc[list] = kept;
    }
    doc["nodes"].back()["position"] = {0.0, 0.0, -6.0};
    REQUIRE(doc["nodes"].back()["name"] == "ash");
    doc["entities"][0]["behaviors"] = json::parse(R"([{"kind": "motionScript", "segments": [{"seconds": 0.5}, {"seconds": 12, "speed": 1.1}]}])");
    doc["camera"] = {{"mode", 1}, {"position", {0.0, 2.4, 9.0}}, {"target", {0.0, 0.4, 0.0}}, {"fov", 45.0}, {"orbitSpeed", 0.0}};
    doc["contacts"] = json::parse(R"json({"rules": [{"name": "trodden", "do": [{"mark": {"shape": "trail", "depth": 0, "flatten": 1, "size": 1.7}}]}]})json");
    const fs::path file = written(doc, "smoothly");
    for (const int fps : {30, 60}) {
        Show show(file, fps);
        constexpr float kHigh = 0.5f; // metres, of one blade
        struct Blade {
            glm::vec2 at{0.0f};
            std::vector<glm::vec3> tip;
        };
        std::vector<Blade> blades; // wherever somebody will have trodden
        std::vector<std::vector<contact::Press>> frames;
        for (int f = 0; f <= 9 * fps; ++f) {
            show.tick();
            frames.push_back(show.engine.composition()->scene().presses.now);
        }
        for (float x = -8.0f; x <= 8.0f; x += 0.4f) {
            for (float z = -4.4f; z <= 8.0f; z += 0.4f) { // not where they stood before they set off
                if (glm::length(contact::pushAt(frames.back(), {x, z})) > 0.6f) {
                    blades.push_back({{x, z}, {}});
                }
            }
        }
        std::size_t went = 0, stood = 0;
        float longestOfAll = 0.0f;
        float most = 0.0f;
        for (Blade& b : blades) {
            for (const auto& presses : frames) {
                b.tip.push_back(contact::leanOf(contact::pushAt(presses, b.at), kHigh, kHigh));
            }
            float down = 0.0f;
            for (const glm::vec3& t : b.tip) {
                down = std::max(down, glm::length(t));
            }
            std::size_t first = 0, last = 0;
            while (glm::length(b.tip[first]) < 0.05f * down) {
                ++first;
            }
            for (last = first; glm::length(b.tip[last]) < 0.9f * down;) {
                ++last;
            }
            if (first == 0) { // somebody stood here from the start
                continue;
            }
            ++went;
            int still = 0, longest = 0;
            for (std::size_t i = first; i <= last; ++i) {
                const float speed = glm::length(b.tip[i] - b.tip[i - 1]) * static_cast<float>(fps); // metres a second
                most = std::max(most, speed);
                still = speed < 0.02f ? still + 1 : 0;
                longest = std::max(longest, still);
            }
            const float seconds = static_cast<float>(longest) / static_cast<float>(fps);
            longestOfAll = std::max(longestOfAll, seconds);
            stood += seconds > 0.07f ? 1u : 0u;
        }
        INFO(fps << " pictures a second, " << went << " blades, " << stood << " of them stopped on the way, for up to " << longestOfAll << " s, fastest " << most << " m/s");
        CHECK(went > 20);
        CHECK(stood == 0);
        CHECK(most < 5.0f);
    }
}

TEST_CASE("prints on a bridge and on the ground under it are kept apart, though a ramp joins the two", "[contact][adr3246][adr3247]") {
    // The two are drawn from above into one square unless each is known to be over or under the other (ADR-3247).
    const auto across = [](Made& p, double at, bool crowd) { // up a ramp, over the bridge and down
        for (int i = 0; i <= 80; ++i) {
            const float x = -12.0f + 0.3f * static_cast<float>(i);
            p.marks.add(foot(at + 0.4 * i, {x, 1.9f * std::clamp((9.0f - std::abs(x)) / 4.0f, 0.0f, 1.0f), 0.2f * static_cast<float>(i % 2)}, crowd), p.responder);
        }
    };
    const auto under = [](Made& p, double at, bool crowd) {
        for (int i = 0; i <= 50; ++i) {
            p.marks.add(foot(at + 0.4 * i, {0.2f * static_cast<float>(i % 2), 0.0f, -7.5f + 0.3f * static_cast<float>(i)}, crowd), p.responder);
        }
    };
    for (const bool crowd : {false, true}) {
        for (const bool bridgeFirst : {false, true}) {
            INFO((crowd ? "a crowd, " : "one, ") << (bridgeFirst ? "over it first" : "under it first"));
            Made p(rulesOf({{"depth", 0.05}}));
            bridgeFirst ? across(p, 0.0, crowd) : under(p, 0.0, crowd);
            bridgeFirst ? under(p, 40.0, crowd) : across(p, 40.0, crowd);
            const auto all = p.at(100.0);
            int over = 0, mixed = 0;
            for (const MarkNow& a : all) {
                for (const MarkNow& b : all) {
                    const glm::vec3 to = b.mark->point - a.mark->point;
                    if (to.y > 1.0f && std::max(std::abs(to.x), std::abs(to.z)) < 0.5f) {
                        ++over;
                        mixed += a.mark->storey == b.mark->storey ? 1 : 0;
                    }
                }
            }
            CHECK(over > 5);
            CHECK(mixed == 0);
        }
    }
    // A ramp with nothing under it needs no second storey.
    Made alone(rulesOf({{"depth", 0.05}}));
    across(alone, 0.0, false);
    const auto all = alone.at(100.0);
    CHECK(std::all_of(all.begin(), all.end(), [](const MarkNow& m) { return m.mark->storey == 0; }));
}

TEST_CASE("a mark lies on the ground alone, and a trail follows a body and not its feet", "[contact][adr3246]") {
    Made prints(rulesOf(json::object()));
    for (const With with : {With::Water, With::Plant, With::Character, With::Object}) {
        Cause c = foot(1.0, {});
        c.with = with;
        prints.marks.add(c, prints.responder);
    }
    CHECK(prints.marks.empty());
    Cause way = foot(1.0, {});
    way.kind = Kind::Body;
    way.path = true;
    way.size = 0.6f;
    prints.marks.add(way, prints.responder);
    CHECK(prints.marks.empty());
    Cause fell = foot(1.0, {});
    fell.kind = Kind::Landing;
    fell.size = 4.0f;
    prints.marks.add(fell, prints.responder);
    REQUIRE(prints.at(2.0).size() == 1);
    CHECK(prints.at(2.0)[0].mark->shape == MarkShape::Round);
    CHECK(prints.at(2.0)[0].mark->length == 4.0f);
    Made trail(rulesOf({{"shape", "trail"}}));
    trail.marks.add(foot(1.0, {}), trail.responder);
    CHECK(trail.marks.empty());
    trail.marks.add(way, trail.responder);
    REQUIRE(trail.at(2.0).size() == 1);
    CHECK(trail.at(2.0)[0].mark->width == Catch::Approx(0.6f));
}
