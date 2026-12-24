// What contacts cost, and how far a live run's drift from a scan's (docs/contact-interaction/02-options.md §9). Hidden:
// it prints numbers and judges nothing.
//
//   avgen_tests "[contact-measure]"                            the clearing, with 24 walkers
//   AVGEN_CONTACT_SCENE=path avgen_tests "[contact-measure]"   a scene or a project

#include "app/contact_scan.hpp"
#include "app/engine.hpp"
#include "contact/recorder.hpp"
#include "core/time.hpp"
#include "scene/composition.hpp"
#include "support/contact_clearing.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <map>
#include <random>
#include <tuple>
#include <vector>

using namespace avgen;

namespace {

std::filesystem::path subject() {
    if (const char* given = std::getenv("AVGEN_CONTACT_SCENE")) {
        return given;
    }
    nlohmann::json doc = test::contacts::clearing();
    for (int i = 3; i < 24; ++i) {
        const std::string name = fmt::format("walker_{}", i);
        doc["nodes"].push_back(test::contacts::walker(name.c_str(), {-10.0f + static_cast<float>(i % 6) * 4.0f, 0.0f, -8.0f + static_cast<float>(i / 6) * 4.0f}));
        doc["entities"].push_back(test::contacts::mind(name.c_str(), 91u + static_cast<unsigned>(i)));
    }
    const std::filesystem::path file = test::contacts::scratch() / "measure.scene.json";
    std::ofstream(file) << doc.dump();
    return file;
}

std::unique_ptr<app::Engine> opened(const std::filesystem::path& file) {
    auto engine = std::make_unique<app::Engine>(app::EngineMode::Offline);
    engine->setLiveControl(false);
    const auto loaded = engine->loadFile(file);
    INFO((loaded ? std::string{} : loaded.error().message));
    REQUIRE(loaded.has_value());
    return engine;
}

// A live show's frames: a little uneven, and one in thirty dropped.
class UnevenClock final : public FrameClock {
public:
    FrameTime tick() override {
        if (started_) {
            current_.deltaTime = jitter_(random_) < 0.03 ? 2.0 / 60.0 : (1.0 / 60.0) * (0.94 + 0.12 * jitter_(random_));
            current_.renderTime += current_.deltaTime;
            ++current_.frameIndex;
        }
        started_ = true;
        return current_;
    }
    [[nodiscard]] FrameTime current() const override { return current_; }
    void seek(double renderTime) override { current_.renderTime = renderTime; }

private:
    FrameTime current_{};
    bool started_ = false;
    std::mt19937 random_{7};
    std::uniform_real_distribution<double> jitter_{0.0, 1.0};
};

double millisecondsOf(const auto& fn) {
    const auto from = std::chrono::steady_clock::now();
    fn();
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
}

} // namespace

TEST_CASE("measure: what recording contacts costs, and a live run against the scan", "[.][contact-measure]") {
    const std::filesystem::path file = subject();
    constexpr double kSeconds = 30.0;
    std::vector<double> off, on, measured;
    std::size_t contacts = 0;
    std::size_t feet = 0;
    std::size_t bodies = 0;
    std::size_t bytes = 0;
    contact::ContactLog exact;
    for (int round = 0; round < 3; ++round) {
        for (const int mode : {0, 1, 2}) {
            const auto engine = opened(file);
            engine->composition()->setContactRecording(mode > 0);
            engine->composition()->setContactMeasuring(mode > 1);
            engine->update(FrameTime{});
            const double ms = millisecondsOf([&] { engine->seekSeconds(kSeconds); });
            (mode == 0 ? off : mode == 1 ? on : measured).push_back(ms);
            if (mode == 1) {
                exact = engine->composition()->contacts()->log();
                contacts = exact.records().size();
                bodies = engine->composition()->contacts()->bodies().size();
                bytes = contacts * sizeof(contact::Record) + exact.path().size() * sizeof(contact::PathSample);
                feet = 0;
                for (std::size_t i = 0; i < contacts; ++i) {
                    feet += exact.records()[i].kind == contact::Kind::Foot ? 1u : 0u;
                }
            }
        }
    }
    const auto best = [](const std::vector<double>& v) { return *std::min_element(v.begin(), v.end()); };
    const double steps = kSeconds * 60.0;
    fmt::print("CONTACTS {}\n  {} bodies, {} contacts ({} footfalls) in {} s\n", file.filename().string(), bodies, contacts, feet, kSeconds);
    fmt::print("  seek: {:.1f} ms without, {:.1f} ms recording, {:.1f} ms recording and measuring drawn feet\n", best(off), best(on), best(measured));
    if (contacts > 0) {
        const double count = static_cast<double>(contacts);
        fmt::print("  recording: {:.1f} us a contact, {:.2f} us a step and body; with drawn feet: {:.1f} us a contact\n",
                   1000.0 * (best(on) - best(off)) / count, 1000.0 * (best(on) - best(off)) / steps / static_cast<double>(std::max<std::size_t>(bodies, 1)),
                   1000.0 * (best(measured) - best(off)) / count);
        fmt::print("  memory: {:.0f} bytes a contact, path samples included ({} bytes a record)\n", static_cast<double>(bytes) / count, sizeof(contact::Record));
    }

    // An authored contact is one record written.
    contact::ContactLog written;
    const contact::NameId who = written.intern("someone");
    const contact::NameId part = written.intern("left_hand");
    constexpr int kWritten = 200'000;
    const double ms = millisecondsOf([&] {
        for (int i = 0; i < kWritten; ++i) {
            contact::Record r;
            r.begin = i * 0.01;
            r.entity = who;
            r.part = part;
            r.origin = contact::Origin::Authored;
            written.end(written.begin(r), r.begin + 0.005);
        }
    });
    fmt::print("  authored: {:.3f} us a contact\n", 1000.0 * ms / kWritten);

    // The tools' own scan, for a project; the seek above for a bare scene.
    const auto fps = [&] { return opened(file)->renderSettings().fps; }();
    if (auto scanned = app::scanContacts(file, app::ContactScanKey{.fps = 60.0}, kSeconds)) {
        exact = (*scanned)->log;
        contacts = exact.records().size();
        fmt::print("  scan: {} contacts in {:.2f} s, exact {} (the project renders at {} a second)\n", contacts, (*scanned)->tookSeconds, (*scanned)->exact, fps);
    }

    // Played through as a render plays it, it is the scan, contact for contact.
    const auto play = [&](FrameClock& clock) {
        auto engine = opened(file);
        engine->setDetailLimits(scene::DetailLimits::offlineDefault());
        engine->setSeekFrameRate(60.0);
        engine->composition()->setContactRecording(true);
        engine->seekSeconds(0.0);
        for (double now = 0.0; now < kSeconds - 1e-6;) {
            const FrameTime t = engine->tick(clock);
            engine->setViewport(640, 360);
            engine->update(t);
            now = t.renderTime;
        }
        return engine;
    };
    FixedStepClock steady(60.0);
    steady.restartAt(0.0);
    const auto even = play(steady);
    const contact::ContactLog& played = even->composition()->contacts()->log();
    std::size_t same = 0;
    std::size_t first = std::min(played.records().size(), contacts);
    for (std::size_t i = std::min(played.records().size(), contacts); i-- > 0;) {
        const contact::Record& a = played.records()[i];
        const contact::Record& b = exact.records()[i];
        const bool equal = a.begin == b.begin && a.point == b.point && played.idOf(a) == exact.idOf(b);
        same += equal ? 1u : 0u;
        first = equal ? first : i;
    }
    fmt::print("  played, even frames: {} contacts against {}, {} identical in order\n", played.records().size(), contacts, same);
    if (first < std::min(played.records().size(), contacts)) {
        const contact::Record& a = played.records()[first];
        const contact::Record& b = exact.records()[first];
        fmt::print("  first difference: {} at {:.4f} against {} at {:.4f}\n", played.idOf(a), a.begin, exact.idOf(b), b.begin);
    }

    // The same piece at a live show's uneven frames.
    UnevenClock uneven;
    const auto live = play(uneven);
    // Each live contact with the scan's nearest in time between the same two things.
    using Pair = std::tuple<std::string, std::string, std::string>;
    const auto pairOf = [](const contact::ContactLog& l, const contact::Record& r) {
        return Pair{std::string(l.name(r.entity)), std::string(l.name(r.part)), std::string(l.name(r.other))};
    };
    std::map<Pair, std::vector<const contact::Record*>> scanned;
    for (std::size_t i = 0; i < exact.records().size(); ++i) {
        scanned[pairOf(exact, exact.records()[i])].push_back(&exact.records()[i]);
    }
    const contact::ContactLog& log = live->composition()->contacts()->log();
    std::vector<double> late, apart;
    std::size_t unmatched = 0;
    for (std::size_t i = 0; i < log.records().size(); ++i) {
        const contact::Record& r = log.records()[i];
        const auto it = scanned.find(pairOf(log, r));
        if (it == scanned.end()) {
            ++unmatched;
            continue;
        }
        const contact::Record* nearest = *std::min_element(it->second.begin(), it->second.end(), [&](const contact::Record* a, const contact::Record* b) {
            return std::abs(a->begin - r.begin) < std::abs(b->begin - r.begin);
        });
        late.push_back(std::abs(r.begin - nearest->begin));
        apart.push_back(static_cast<double>(glm::length(r.point - nearest->point)));
    }
    std::sort(late.begin(), late.end());
    std::sort(apart.begin(), apart.end());
    const auto at = [](const std::vector<double>& v, double p) { return v.empty() ? 0.0 : v[static_cast<std::size_t>(p * static_cast<double>(v.size() - 1))]; };
    fmt::print("  live, uneven frames: {} contacts against {}, {} with no partner; apart in time median {:.3f} s, 95% {:.3f} s, worst {:.3f} s; "
               "in place median {:.3f} m, 95% {:.3f} m, worst {:.3f} m\n",
               log.records().size(), contacts, unmatched, at(late, 0.5), at(late, 0.95), at(late, 1.0), at(apart, 0.5), at(apart, 0.95), at(apart, 1.0));
}

// Who sets a foot on a model rather than on terrain, and when. AVGEN_CONTACT_SCENE names the piece.
TEST_CASE("measure: footfalls on models", "[.][contact-on-models]") {
    const std::filesystem::path file = subject();
    const auto engine = opened(file);
    engine->composition()->setContactRecording(true);
    engine->update(FrameTime{});
    engine->seekSeconds(120.0);
    const contact::ContactLog& log = engine->composition()->contacts()->log();
    std::map<std::string, int> on;
    fmt::print("ON MODELS {}\n", file.filename().string());
    for (std::size_t i = 0; i < log.records().size(); ++i) {
        const contact::Record& r = log.records()[i];
        const std::string name(log.name(r.other));
        const scene::CompositionNode* node = engine->composition()->findNode(name);
        if (r.kind != contact::Kind::Foot || name.empty() || (node != nullptr && node->kind == scene::NodeKind::Terrain) || name == "ground") {
            continue;
        }
        if (on[std::string(log.name(r.entity)) + " on " + name]++ == 0) {
            fmt::print("  {} on {} at {:.2f} s, height {:.2f}\n", log.name(r.entity), name, r.begin, r.point.y);
        }
    }
    for (const auto& [who, n] : on) {
        fmt::print("  {}: {}\n", who, n);
    }
}

// What plants answering costs each frame of a play, and a seek, on the processor. AVGEN_CONTACT_SCENE names the piece.
TEST_CASE("measure: what bending plants costs", "[.][contact-press-cost]") {
    const std::filesystem::path file = subject();
    std::vector<double> frame[2], seek[2];
    std::size_t most = 0;
    std::size_t plants = 0;
    bool records = false;
    for (int round = 0; round < 3; ++round) {
        for (const int on : {0, 1}) {
            auto engine = opened(file);
            engine->composition()->setContactResponses(on != 0);
            engine->setSeekFrameRate(60.0);
            engine->seekSeconds(0.0);
            FixedStepClock clock(60.0);
            clock.restartAt(0.0);
            for (double now = 0.0; now < 10.0;) {
                const FrameTime t = engine->tick(clock);
                engine->setViewport(640, 360);
                const double ms = millisecondsOf([&] { engine->update(t); });
                if (now > 1.0) {
                    frame[on].push_back(ms);
                }
                now = t.renderTime;
                most = std::max(most, engine->composition()->scene().presses.now.size());
            }
            if (on != 0) {
                records = engine->composition()->contacts() != nullptr;
                plants = records ? engine->composition()->contacts()->plants().size() : 0;
            }
            seek[on].push_back(millisecondsOf([&] { engine->seekSeconds(20.0); }));
        }
    }
    for (auto& v : frame) {
        std::sort(v.begin(), v.end());
    }
    const auto at = [](const std::vector<double>& v, double q) { return v[static_cast<std::size_t>(q * static_cast<double>(v.size() - 1))]; };
    fmt::print("PRESSES {}\n  records {}, {} plants, at most {} presses in a frame\n", file.filename().string(), records, plants, most);
    fmt::print("  a played frame: median {:.3f} ms without, {:.3f} ms with; 95% {:.3f} and {:.3f}\n", at(frame[0], 0.5), at(frame[1], 0.5),
               at(frame[0], 0.95), at(frame[1], 0.95));
    fmt::print("  a seek to 20 s: {:.1f} ms without, {:.1f} ms with\n", *std::min_element(seek[0].begin(), seek[0].end()),
               *std::min_element(seek[1].begin(), seek[1].end()));
}

// Where every foot that the ground drives is drawn, once a second, for comparing two builds; and how far a scrub to a second
// is from a play that reached it. AVGEN_CONTACT_SCENE names the piece, AVGEN_CONTACT_OUT the file, AVGEN_CONTACT_SECONDS how long.
TEST_CASE("measure: where planted feet are drawn", "[.][contact-planted-feet]") {
    const std::filesystem::path file = subject();
    const char* given = std::getenv("AVGEN_CONTACT_SECONDS");
    const int seconds = given != nullptr ? std::atoi(given) : 60;
    using Feet = std::map<std::string, glm::vec3>;
    const auto feetOf = [](app::Engine& engine) {
        Feet out;
        const scene::Composition& comp = *engine.composition();
        for (const auto& node : comp.nodes()) {
            for (const scene::RigId id : node->rigs) {
                const scene::SkinnedRig& rig = comp.scene().rigs[id];
                std::vector<glm::mat4> model;
                for (const scene::PoseLayer& layer : rig.layers.layers()) {
                    const int joint = layer.kind == scene::PoseLayerKind::Foot && layer.drive == scene::PoseLayerDrive::Ground ? rig.skeleton.find(layer.chainTip) : -1;
                    if (joint < 0) {
                        continue;
                    }
                    if (model.empty()) {
                        scene::poseToModel(rig.skeleton, rig.pose, model);
                    }
                    out[node->name + "/" + layer.chainTip] = glm::vec3(comp.nodeWorldTransform(*node).matrix() * model[static_cast<std::size_t>(joint)][3]);
                }
            }
        }
        return out;
    };
    const auto start = [&] {
        auto engine = opened(file);
        engine->setDetailLimits(scene::DetailLimits::offlineDefault());
        engine->setSeekFrameRate(60.0);
        engine->setViewport(640, 360);
        return engine;
    };
    std::vector<Feet> played;
    {
        auto engine = start();
        engine->seekSeconds(0.0);
        FixedStepClock clock(60.0);
        clock.restartAt(0.0);
        for (int f = 0; f <= seconds * 60; ++f) {
            engine->update(engine->tick(clock));
            if (f % 60 == 0) {
                played.push_back(feetOf(*engine));
            }
        }
    }
    if (const char* out = std::getenv("AVGEN_CONTACT_OUT")) {
        std::ofstream to(out);
        for (std::size_t s = 0; s < played.size(); ++s) {
            for (const auto& [who, at] : played[s]) {
                to << fmt::format("{}\t{}\t{:.6f}\t{:.6f}\t{:.6f}\n", s, who, at.x, at.y, at.z);
            }
        }
    }
    float worst = 0.0f;
    for (const int s : {seconds / 5, seconds / 2, seconds}) {
        auto engine = start();
        engine->seekSeconds(static_cast<double>(s));
        FixedStepClock clock(60.0);
        clock.restartAt(static_cast<double>(s));
        engine->update(engine->tick(clock));
        for (const auto& [who, at] : feetOf(*engine)) {
            const float apart = glm::length(at - played[static_cast<std::size_t>(s)].at(who));
            worst = std::max(worst, apart);
            if (apart > 0.001f) {
                fmt::print("  at {} s, {}: {:.4f} m\n", s, who, apart);
            }
        }
    }
    fmt::print("PLANTED {}: {} feet over {} s; a scrub is at most {:.6f} m from a play\n", file.filename().string(), played.front().size(), seconds, worst);
}

// Which way of getting to a second changes what touched what, and where everyone stands. AVGEN_CONTACT_SCENE names the piece.
TEST_CASE("measure: contacts by every way of getting there", "[.][contact-ways]") {
    const std::filesystem::path file = subject();
    struct Way {
        const char* name;
        std::vector<double> stops; // empty: played
        bool update;
        bool seekFirst;
    };
    const auto run = [&](const Way& w, double seconds) {
        auto engine = opened(file);
        engine->setDetailLimits(scene::DetailLimits::offlineDefault());
        engine->setSeekFrameRate(60.0);
        engine->composition()->setContactRecording(true);
        engine->setViewport(640, 360);
        if (w.update) {
            engine->update(FrameTime{});
        }
        for (const double to : w.stops) {
            engine->seekSeconds(std::min(to, seconds));
        }
        if (w.stops.empty()) {
            if (w.seekFirst) {
                engine->seekSeconds(0.0);
            }
            FixedStepClock clock(60.0);
            clock.restartAt(0.0);
            for (int f = 0; f <= static_cast<int>(seconds * 60.0 + 0.5); ++f) {
                engine->update(engine->tick(clock));
            }
        }
        return engine;
    };
    const auto compare = [&](const Way& a, const Way& b, double seconds) {
        const auto x = run(a, seconds);
        const auto y = run(b, seconds);
        const contact::ContactLog& p = x->composition()->contacts()->log();
        const contact::ContactLog& q = y->composition()->contacts()->log();
        fmt::print("WAY to {} s: {} {} contacts, {} {}\n", seconds, a.name, p.records().size(), b.name, q.records().size());
        const auto missing = [&](const contact::ContactLog& from, const contact::ContactLog& in, const char* label) {
            int shown = 0;
            for (std::size_t i = 0; i < from.records().size(); ++i) {
                const contact::Record& r = from.records()[i];
                bool found = false;
                for (std::size_t k = 0; k < in.records().size() && !found; ++k) {
                    const contact::Record& s = in.records()[k];
                    found = s.begin == r.begin && s.point == r.point && in.name(s.entity) == from.name(r.entity) && in.name(s.part) == from.name(r.part);
                }
                if (!found && shown++ < 5) {
                    fmt::print("WAY   only {}: {} {} {:.7f}..{:.7f} ({:.6f} {:.6f} {:.6f})\n", label, from.idOf(r), from.name(r.other), r.begin, r.end, r.point.x, r.point.y, r.point.z);
                }
            }
            fmt::print("WAY   only {}: {} in all\n", label, shown);
        };
        const contact::PlantField& pf = x->composition()->contacts()->plants();
        const contact::PlantField& qf = y->composition()->contacts()->plants();
        int plantsApart = pf.size() == qf.size() ? 0 : -1;
        for (std::uint32_t k = 0; plantsApart >= 0 && k < pf.size(); ++k) {
            if ((pf[k].root != qf[k].root || pf[k].radius != qf[k].radius || pf[k].height != qf[k].height) && plantsApart++ < 4) {
                fmt::print("WAY   plant {} {}: root by {} m, radius {} against {}, height {} against {}\n", pf.kind(pf[k]).node, k, glm::length(pf[k].root - qf[k].root), pf[k].radius,
                           qf[k].radius, pf[k].height, qf[k].height);
            }
        }
        fmt::print("WAY   plants apart: {} of {}\n", plantsApart, pf.size());
        missing(p, q, a.name);
        missing(q, p, b.name);
        for (const auto& e : x->composition()->entityWorld().entities()) {
            const entity::Entity* other = y->composition()->entityWorld().find(e->name());
            if (other != nullptr && e->state().position() != other->state().position()) {
                fmt::print("WAY   stands elsewhere: {} by {:.6f} m\n", e->name(), glm::length(e->state().position() - other->state().position()));
            }
            const std::string node = e->desc().node.empty() ? e->name() : e->desc().node;
            for (const char* what : {"position", "rotation", "scale", "visible"}) {
                const params::IParameter* u = x->params().find("nodes/" + node + "/" + what);
                const params::IParameter* v = y->params().find("nodes/" + node + "/" + what);
                for (std::size_t c = 0; u != nullptr && v != nullptr && c < u->componentCount(); ++c) {
                    if (u->finalComponent(c) != v->finalComponent(c)) {
                        fmt::print("WAY   drawn elsewhere: {} {}[{}] {} against {}, base {} against {}\n", node, what, c, u->finalComponent(c), v->finalComponent(c), u->baseComponent(c), v->baseComponent(c));
                    }
                }
            }
        }
    };
    const Way one{"one seek", {1e9}, true, false};
    const Way played{"played", {}, false, false};
    const Way render{"as a render", {}, false, true};
    for (const double to : {15.3, 30.0}) {
        compare(render, one, to);
    }
    compare(one, Way{"stops at 5 10 15 20 25", {5.0, 10.0, 15.0, 20.0, 25.0, 1e9}, true, false}, 30.0);
    compare(played, render, 5.0);
}
