// The flash limit (ADR-3462): a strike lights its channel at most twice, and all the lightning of a scene flashes
// at most twice in any second, whatever fires it. Counted on what is drawn (the bolts' own light) and on what it
// throws (the flash and the sky flash), through the two builders the engine uses, so it holds for the code before
// the limit too -- which it fails.

#include "world/effects/bolt_path.hpp"
#include "world/effects/effect_instance.hpp"
#include "world/effects/effect_registry.hpp"
#include "world/effects/effect_trigger.hpp"
#include "world/effects/entity_fx.hpp"
#include "world/effects/history_bank.hpp"
#include "world/effects/ribbon_frame.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <tuple>
#include <vector>

using namespace avgen;

namespace {

struct Storm {
    std::vector<world::EffectInstance> effects;
    std::vector<world::TriggerMarker> markers;
    std::vector<world::ShotSpan> shots;
};

world::EffectInstance strikeAt(const std::string& id, float x) {
    world::EffectInstance e = world::makeEffect(world::EffectKind::Lightning, id);
    e.id = id;
    e.owner = world::EffectOwner::world();
    e.wave.source.kind = world::SourceKind::World;
    e.wave.source.position = glm::vec3(x, 0.0f, 0.0f);
    return e;
}

world::EffectInstance repeating(const std::string& id, float x, double period, double phase) {
    world::EffectInstance e = strikeAt(id, x);
    e.timing.trigger = world::Trigger{};
    e.timing.trigger.source = world::TriggerSource::Repeat;
    e.timing.trigger.period = period;
    e.timing.trigger.phase = phase;
    return e;
}

struct Drawn {
    world::EntityFxFrame fx;
    world::RibbonFrame ribbons;
};

Drawn frame(const Storm& storm, double seconds) {
    world::TriggerClock clock;
    clock.setMarkers(storm.markers);
    clock.setFrame(seconds);
    world::EffectContext ctx;
    ctx.seconds = seconds;
    ctx.triggers = &clock;
    ctx.shots = storm.shots;
    ctx.cameraPosition = glm::vec3(0.0f, 30.0f, 260.0f);
    Drawn d;
    std::vector<world::EffectStatus> status(storm.effects.size());
    std::vector<std::string> reasons(storm.effects.size());
    world::HistoryBank history;
    world::buildEntityFxFrame(storm.effects, ctx, d.fx, {}, status, reasons);
    world::buildRibbonFrame(storm.effects, ctx, history, d.ribbons, {}, status, reasons);
    return d;
}

// How much light the bolts themselves are on screen: radiance times area, over every strip.
double boltLight(const Drawn& d) {
    double sum = 0.0;
    for (const world::RibbonStrip& s : d.ribbons.strips) {
        for (std::uint32_t i = s.firstVertex; i + 2 < s.firstVertex + s.vertexCount; i += 2) {
            const world::RibbonVertex& a = d.ribbons.vertices[i];
            const world::RibbonVertex& b = d.ribbons.vertices[i + 2];
            const double length = glm::length(glm::vec3(b.positionSide) - glm::vec3(a.positionSide));
            const double width = 0.5 * static_cast<double>(a.tangentWidth.w + b.tangentWidth.w);
            sum += 0.5 * static_cast<double>(a.color.g * a.color.a + b.color.g * b.color.a) * width * length;
        }
    }
    return sum;
}

double flashLight(const Drawn& d) {
    double sum = 0.0;
    for (std::size_t i = 0; i < d.fx.lights.count; ++i) {
        sum += static_cast<double>(d.fx.lights.lights[i].intensity);
    }
    return sum;
}

double skyLight(const Drawn& d) {
    double sum = 0.0;
    for (std::size_t i = 0; i < d.fx.lights.count; ++i) {
        sum += static_cast<double>(d.fx.lights.lights[i].skyFlash);
    }
    return sum;
}

// When each flash of a curve peaks. A flash is a rise and a fall, each of more than a tenth of a full one: the
// measure photosensitivity guidance uses.
std::vector<double> flashes(const std::vector<double>& curve, double rate, double full) {
    std::vector<double> peaks;
    const double enough = 0.1 * full;
    double low = curve.front();
    double high = curve.front();
    std::size_t at = 0;
    bool up = false;
    for (std::size_t i = 0; i < curve.size(); ++i) {
        const double v = curve[i];
        if (!up) {
            low = std::min(low, v);
            if (v > low + enough) {
                up = true;
                high = v;
                at = i;
            }
        } else if (v > high) {
            high = v;
            at = i;
        } else if (v < high - enough) {
            peaks.push_back(static_cast<double>(at) / rate);
            up = false;
            low = v;
        }
    }
    return peaks;
}

std::size_t mostInASecond(const std::vector<double>& peaks) {
    std::size_t most = 0;
    for (std::size_t i = 0; i < peaks.size(); ++i) {
        std::size_t n = 0;
        while (i + n < peaks.size() && peaks[i + n] - peaks[i] <= 1.0) {
            ++n;
        }
        most = std::max(most, n);
    }
    return most;
}

// One full flash of each measure: the height of a lone strike's first stroke, of the kind the storm is made of.
struct Curves {
    std::vector<double> bolt, flash, sky;
};
constexpr double kRate = 120.0;
Curves play(const Storm& storm, double seconds) {
    Curves c;
    for (int i = 0; i < static_cast<int>(seconds * kRate); ++i) {
        const Drawn d = frame(storm, static_cast<double>(i) / kRate);
        c.bolt.push_back(boltLight(d));
        c.flash.push_back(flashLight(d));
        c.sky.push_back(skyLight(d));
    }
    return c;
}
double peak(const std::vector<double>& v) { return *std::max_element(v.begin(), v.end()); }

} // namespace

TEST_CASE("a strike flashes twice and no more: its bolt, its light and the sky", "[bolt][flashlimit]") {
    for (const char* style : {"", "Storm Strike", "Beat Lightning", "Divine Smite", "Red Sprite"}) {
        for (const float asked : {-1.0f, 4.0f}) { // as it comes, and with a setting that asks for more
            Storm storm;
            world::EffectInstance e = repeating("one", 0.0f, 100.0, 0.5);
            if (*style != '\0') {
                REQUIRE(world::applyEffectStyle(e, world::EffectKind::Lightning, style));
                e.timing.trigger = world::Trigger{};
                e.timing.trigger.source = world::TriggerSource::Repeat;
                e.timing.trigger.period = 100.0;
                e.timing.trigger.phase = 0.5;
            }
            if (asked >= 0.0f) {
                e.values.setFloat("lightning/restrikes", asked);
                e.values.setFloat("lightning/strokeDuration", 0.6f);
            }
            storm.effects.push_back(e);
            const Curves c = play(storm, 4.0);
            INFO((*style != '\0' ? style : "as made") << ", restrikes asked for " << asked);
            CHECK(flashes(c.bolt, kRate, peak(c.bolt)).size() == 2);
            CHECK(flashes(c.flash, kRate, peak(c.flash)).size() == 2);
            CHECK(flashes(c.sky, kRate, peak(c.sky)).size() == 2);
            // After the second, only a fall: nothing flickers on the way out.
            const std::vector<double> peaks = flashes(c.bolt, kRate, peak(c.bolt));
            if (!peaks.empty()) {
                double rises = 0.0;
                for (auto i = static_cast<std::size_t>(peaks.back() * kRate + 0.5) + 1; i < c.bolt.size(); ++i) {
                    rises = std::max(rises, c.bolt[i] - c.bolt[i - 1]);
                }
                CHECK(rises < 0.01 * peak(c.bolt));
            }
        }
    }
}

TEST_CASE("the lightning of a scene flashes at most twice in any second", "[bolt][flashlimit]") {
    const auto check = [](const std::string& what, const Storm& storm, double seconds, std::size_t atLeast) {
        Storm lone; // one strike of the storm's own kind, for what a full flash is
        lone.effects.push_back(repeating("lone", 0.0f, 100.0, 0.5));
        const Curves one = play(lone, 1.0);
        const Curves c = play(storm, seconds);
        for (const auto& [name, curve, full] : {std::tuple{"bolt", &c.bolt, peak(one.bolt)},
                                               std::tuple{"light", &c.flash, peak(one.flash)},
                                               std::tuple{"sky", &c.sky, peak(one.sky)}}) {
            const std::vector<double> peaks = flashes(*curve, kRate, full);
            INFO(what << ", " << name << ": " << peaks.size() << " flashes in " << seconds << " s, at most "
                      << mostInASecond(peaks) << " in a second");
            CHECK(mostInASecond(peaks) <= 2);
            CHECK(peaks.size() >= atLeast); // and a dense storm still flashes
        }
    };
    for (const double period : {0.05, 0.11, 0.2, 0.37, 0.5, 0.9}) {
        Storm dense;
        dense.effects.push_back(repeating("dense", 0.0f, period, 0.1));
        check("one every " + std::to_string(period) + " s", dense, 13.0, 8);
    }
    {
        Storm several; // three storms that drift past each other
        several.effects.push_back(repeating("a", -60.0f, 0.83, 0.1));
        several.effects.push_back(repeating("b", 0.0f, 1.07, 0.2));
        several.effects.push_back(repeating("c", 60.0f, 1.31, 0.3));
        check("three storms", several, 17.0, 10);
    }
    {
        Storm windows; // strikes placed by hand, each in a window that closes before the next one opens
        for (int i = 0; i < 12; ++i) {
            world::EffectInstance e = strikeAt("w" + std::to_string(i), static_cast<float>(i) * 8.0f);
            e.activation = world::Activation::Window;
            e.timing = world::Timing{};
            e.timing.fadeIn = 0.0;
            e.timing.fadeOut = 0.0;
            e.timing.windowStart = 1.0 + 0.3 * i;
            e.timing.windowSeconds = 0.28;
            windows.effects.push_back(e);
        }
        check("twelve windows", windows, 6.0, 4);
    }
    {
        Storm music; // a burst on one moment, as a fill of drums fires them
        for (const double t : {2.0, 2.06, 2.12, 2.2, 2.31, 2.33, 2.5, 3.9, 3.97, 4.05, 4.4, 4.42, 5.2, 5.25}) {
            music.markers.push_back({t, "hit"});
        }
        world::EffectInstance e = repeating("hits", 0.0f, 1.0, 0.0);
        e.timing.trigger.source = world::TriggerSource::TimelineMarker;
        e.timing.trigger.name = "hit";
        music.effects.push_back(e);
        check("a burst of markers", music, 7.0, 4);
    }
}

TEST_CASE("no bolt is drawn without its light, and none of it depends on how a moment is reached", "[bolt][flashlimit]") {
    Storm storm;
    storm.effects.push_back(repeating("a", -60.0f, 0.23, 0.1));
    storm.effects.push_back(repeating("b", 60.0f, 0.71, 0.15));
    // Each storm alone in the list of what is drawn, with the other still counted: its bolts against its light.
    const Curves c = play(storm, 9.0);
    const double bolt = peak(c.bolt);
    const double light = peak(c.flash);
    std::size_t faint = 0;
    for (std::size_t i = 0; i < c.bolt.size(); ++i) {
        INFO("at " << static_cast<double>(i) / kRate << " s: bolt " << c.bolt[i] / bolt << ", light " << c.flash[i] / light);
        CHECK((c.bolt[i] / bolt < 0.1 || c.flash[i] / light > 0.03));
        faint += c.bolt[i] > 0.0 && c.flash[i] / light < 0.2 ? 1u : 0u;
    }
    CHECK(faint > 0); // the control: some strikes were held back

    for (const double t : {0.37, 3.01, 4.02, 6.6, 8.97}) {
        const Drawn played = [&] {
            for (double s = std::max(t - 0.5, 0.0); s < t; s += 1.0 / 60.0) {
                static_cast<void>(frame(storm, s));
            }
            return frame(storm, t);
        }();
        static_cast<void>(frame(storm, t + 3.0));
        world::boltCache().clear();
        const Drawn scrubbed = frame(storm, t);
        INFO("at " << t);
        REQUIRE(played.ribbons.vertices.size() == scrubbed.ribbons.vertices.size());
        CHECK(std::memcmp(played.ribbons.vertices.data(), scrubbed.ribbons.vertices.data(),
                          played.ribbons.vertices.size() * sizeof(world::RibbonVertex)) == 0);
        CHECK(flashLight(played) == flashLight(scrubbed));
    }
}

TEST_CASE("a new strike does not put out the ones still glowing", "[bolt][flashlimit]") {
    // A delay and a fade-in belong to the strike that has them, and an event that rounds to just past the frame
    // it is on must not blank that frame.
    for (const auto& [delay, fadeIn] : {std::pair{0.0, 0.0}, std::pair{0.2, 0.0}, std::pair{0.0, 0.1}}) {
        Storm storm;
        world::EffectInstance e = repeating("a", 0.0f, 0.3, 0.1);
        e.values.setFloat("lightning/afterglow", 1.5f);
        e.timing.delay = delay;
        e.timing.fadeIn = fadeIn;
        storm.effects.push_back(e);
        const Curves c = play(storm, 9.0);
        std::size_t dark = 0;
        for (auto i = static_cast<std::size_t>(1.0 * kRate); i < c.bolt.size(); ++i) {
            dark += c.bolt[i] > 0.0 ? 0u : 1u;
        }
        INFO("delay " << delay << ", fade in " << fadeIn << ": " << dark << " dark frames");
        CHECK(dark == 0);
    }
}

TEST_CASE("a strike cools once and is dark when its afterglow ends", "[bolt][flashlimit]") {
    for (const float afterglow : {0.0f, 0.35f, 1.2f}) {
        Storm storm;
        world::EffectInstance e = repeating("one", 0.0f, 100.0, 0.5);
        e.values.setFloat("lightning/leader", 0.07f);
        e.values.setFloat("lightning/strokeDuration", 0.16f);
        e.values.setFloat("lightning/afterglow", afterglow);
        storm.effects.push_back(e);
        const double fall = static_cast<double>(std::max(afterglow, 0.2f));
        const double end = 0.5 + 0.07 + 0.16 + fall;
        INFO("afterglow " << afterglow);
        CHECK(boltLight(frame(storm, end - 0.2 * fall)) > 0.0);
        CHECK(boltLight(frame(storm, end + 0.01)) == 0.0);
        CHECK(flashLight(frame(storm, end + 0.01)) == 0.0);
    }
}
