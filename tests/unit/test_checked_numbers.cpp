// ADR-3521: nothing that is not a number gets into a parameter, and a route's chain always answers with one. A chain that
// was fine before must answer exactly as it did, so the curve and the spring are also compared, bit for bit, with the
// arithmetic as it stood (`before`).

#include "app/engine.hpp"
#include "control/control_map.hpp"
#include "control/osc.hpp"
#include "core/time.hpp"
#include "params/parameter.hpp"
#include "params/processor.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

using namespace avgen;
using params::CurveType;
using params::ProcessorChain;

namespace {

constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
constexpr float kInf = std::numeric_limits<float>::infinity();
constexpr double kDt = 1.0 / 60.0;

bool same(float a, float b) {
    return std::bit_cast<std::uint32_t>(a) == std::bit_cast<std::uint32_t>(b);
}

namespace before {
float logistic(float x, float steepness) {
    return 1.0f / (1.0f + std::exp(-steepness * (x - 0.5f)));
}
float curve(float x, CurveType type, float amount) {
    const float m = std::fabs(x);
    float shaped = m;
    if (type == CurveType::Power) {
        shaped = std::pow(m, amount);
    } else if (type == CurveType::Log) {
        shaped = std::log1p(amount * m) / std::log1p(amount);
    } else if (type == CurveType::Exp) {
        shaped = std::expm1(amount * m) / std::expm1(amount);
    } else if (type == CurveType::SCurve) {
        const float lo = logistic(0.0f, amount);
        const float hi = logistic(1.0f, amount);
        shaped = (logistic(m, amount) - lo) / (hi - lo);
    }
    return x < 0.0f ? -shaped : shaped;
}
struct Spring {
    float position = 0.0f;
    float velocity = 0.0f;
    float step(float y, double dt, float hz, float damping) {
        const double omega = 2.0 * 3.14159265358979323846 * static_cast<double>(hz);
        const double zeta = static_cast<double>(damping);
        const int steps = std::max(1, static_cast<int>(std::ceil(dt / (1.0 / 480.0) - 1e-9)));
        const double h = dt / static_cast<double>(steps);
        double x = static_cast<double>(position);
        double v = static_cast<double>(velocity);
        const double target = static_cast<double>(y);
        for (int i = 0; i < steps; ++i) {
            v += h * (omega * omega * (target - x) - 2.0 * zeta * omega * v);
            x += h * v;
        }
        position = static_cast<float>(x);
        velocity = static_cast<float>(v);
        return position;
    }
};
} // namespace before

params::Parameter<float> openRange() {
    return params::Parameter<float>({.path = "t/x", .defaultValue = 2.0f, .hardMin = -kInf, .hardMax = kInf});
}

} // namespace

TEST_CASE("A parameter keeps its value when it is given what is not a number", "[params][adr3521]") {
    params::Parameter<float> f({.path = "t/f", .defaultValue = 0.25f, .hardMin = 0.0f, .hardMax = 1.0f});
    f.setBaseComponent(0, 0.5f);
    f.setBaseComponent(0, kNaN);
    CHECK(f.base() == 0.5f);
    f.resetFinal();
    f.setFinalComponent(0, kNaN);
    CHECK(f.value() == 0.5f);
    f.setBaseComponent(0, kInf); // past the end of a range is its end, as it always was
    CHECK(f.base() == 1.0f);

    params::Parameter<int> n({.path = "t/n", .defaultValue = 3, .hardMin = 0, .hardMax = 10});
    n.setBaseComponent(0, kNaN);
    CHECK(n.base() == 3);

    params::Parameter<glm::vec3> v(
        {.path = "t/v", .defaultValue = glm::vec3(1.0f), .hardMin = glm::vec3(0.0f), .hardMax = glm::vec3(9.0f)});
    v.setBase(glm::vec3(2.0f, kNaN, 4.0f));
    CHECK(v.base() == glm::vec3(2.0f, 1.0f, 4.0f));

    auto open = openRange();
    open.setBaseComponent(0, kInf);
    CHECK(open.base() == 2.0f);
    open.setBaseComponent(0, -7.5f);
    CHECK(open.base() == -7.5f);
}

TEST_CASE("An OSC argument that is not a number is not one", "[control][osc][adr3521]") {
    const control::OscMessage m{.address = "/a", .args = {kNaN, kInf, 0.5f, std::numeric_limits<double>::quiet_NaN(), 1e300}};
    for (const std::size_t i : {0u, 1u, 3u, 4u}) {
        INFO("argument " << i);
        CHECK_FALSE(m.hasNumber(i));
        CHECK(m.number(i, 0.25f) == 0.25f);
    }
    CHECK(m.hasNumber(2));
    CHECK(m.number(2) == 0.5f);
    // A hole would move the later values up one place: the message is refused.
    CHECK_FALSE(control::parseDirectOsc({.address = "/avgen/param/t/v", .args = {1.0f, kNaN, 3.0f}}, "/avgen").has_value());
    const auto good = control::parseDirectOsc({.address = "/avgen/param/t/v", .args = {1.0f, 2.0f, 3.0f}}, "/avgen");
    REQUIRE(good.has_value());
    CHECK(good->values == std::vector<float>{1.0f, 2.0f, 3.0f});
}

TEST_CASE("A NaN sent over OSC changes no parameter of a running engine", "[control][osc][adr3521]") {
    app::Engine engine{app::EngineMode::Live};
    engine.useSilentOutputForTest();
    FixedStepClock clock{60.0};
    std::vector<std::pair<std::string, float>> asked;
    for (const auto& p : engine.params().ordered()) {
        if (asked.size() < 40) {
            asked.emplace_back(p->path(), p->baseComponent(0));
        }
    }
    REQUIRE(asked.size() > 10);
    for (const auto& [path, was] : asked) {
        engine.control().injectOsc({.address = "/avgen/param/" + path, .args = {kNaN}});
    }
    engine.update(engine.tick(clock));
    for (const auto& [path, was] : asked) {
        INFO(path);
        CHECK(engine.params().find(path)->baseComponent(0) == was);
        CHECK(std::isfinite(engine.params().find(path)->finalComponent(0)));
    }
}

TEST_CASE("Every curve answers with a number at every amount", "[params][processor][adr3521]") {
    std::vector<float> amounts{1e-45f, 1e-38f, 1e-12f, 1e-8f, 1e-7f, 3e-7f, 1e-3f, 0.5f, 1.0f, 8.0f, 60.0f, 88.0f, 88.7f, 88.8f,
                               89.0f, 200.0f, 1e6f, 1e30f, std::numeric_limits<float>::max(), kInf};
    std::size_t unlike = 0;
    std::size_t compared = 0;
    for (const CurveType type : {CurveType::Linear, CurveType::Power, CurveType::Log, CurveType::Exp, CurveType::SCurve}) {
        for (const float amount : amounts) {
            float last = -1.0f;
            for (int i = -60; i <= 60; ++i) { // 0..1 and the same again past it
                const float x = static_cast<float>(i) / 40.0f;
                const float y = params::applyCurve(x, type, amount);
                INFO("curve " << static_cast<int>(type) << " amount " << amount << " at " << x << " gives " << y);
                REQUIRE(std::isfinite(y));
                if (i >= 0 && i <= 40) {
                    REQUIRE(y >= last); // it never turns back
                    last = y;
                }
                // Where the whole curve was a number before, it is the same number.
                const float one = before::curve(1.0f, type, amount);
                const float was = before::curve(x, type, amount);
                if (std::isfinite(one) && std::isfinite(was)) {
                    ++compared;
                    unlike += same(y, was) ? 0 : 1;
                }
            }
            CHECK(std::fabs(params::applyCurve(0.0f, type, amount)) < 1e-6f);
            CHECK(std::fabs(params::applyCurve(1.0f, type, amount) - 1.0f) < 1e-3f);
        }
    }
    CHECK(compared > 5000);
    CHECK(unlike == 0);
}

TEST_CASE("A spring settles at every frequency and damping, and the settled ones are as they were",
          "[params][processor][adr3521]") {
    std::size_t unlike = 0;
    std::size_t asBefore = 0;
    std::size_t mended = 0;
    for (const float hz : {0.2f, 1.0f, 3.0f, 8.0f, 20.0f, 35.0f, 50.0f}) {
        for (const float damping : {0.0f, 0.1f, 0.5f, 1.0f, 1.3f, 1.5f, 2.0f, 4.0f, 10.0f, 100.0f, 1e6f}) {
            for (const double dt : {1.0 / 24.0, kDt, 1.0 / 144.0, 1.0 / 480.0}) {
                ProcessorChain chain;
                chain.springHz = hz;
                chain.springDamping = damping;
                ProcessorChain::State state;
                before::Spring old;
                REQUIRE(chain.process(0.0f, false, dt, state) == 0.0f);
                float worst = 0.0f;
                float worstBefore = 0.0f;
                std::size_t differ = 0;
                for (int i = 0; i < 600; ++i) {
                    const float input = i < 300 ? 1.0f : 0.25f;
                    const float y = chain.process(input, false, dt, state);
                    const float was = old.step(input, dt, hz, damping);
                    differ += same(y, was) ? 0 : 1;
                    worst = std::max(worst, std::isfinite(y) ? std::fabs(y) : kInf);
                    worstBefore = std::max(worstBefore, std::isfinite(was) ? std::fabs(was) : kInf);
                }
                INFO(hz << " Hz, damping " << damping << ", dt " << dt << ": reached " << worst << ", before " << worstBefore);
                CHECK(worst < 2.6f); // an undamped spring swings to twice its step
                if (worstBefore < 2.6f) {
                    ++asBefore;
                    unlike += differ;
                } else {
                    ++mended;
                }
            }
        }
    }
    CHECK(unlike == 0);
    CHECK(asBefore > 150);
    CHECK(mended > 20); // the springs that ran off before
}
