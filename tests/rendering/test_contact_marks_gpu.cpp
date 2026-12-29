// The marks contacts leave, drawn (ADR-3247): the map says what the marks say whatever order they come in and wherever the
// camera is, a mark shows on the ground it was made in and not above or below it, and a scene with none draws what it drew.
#include "assets/asset_registry.hpp"
#include "assets/image.hpp"
#include "core/log.hpp"
#include "core/time.hpp"
#include "gpu/context.hpp"
#include "gpu/frame_timeline.hpp"
#include "gpu/readback.hpp"
#include "gpu/shader_library.hpp"
#include "params/modulation.hpp"
#include "params/parameter_set.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/composition.hpp"
#include "support/contact_answers.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <memory>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kW = 640, kH = 400;

std::unique_ptr<gpu::Context> makeContext() {
    static bool logInit = false;
    if (!logInit) {
        log::init(log::Level::Warn);
        logInit = true;
    }
    auto ctx = gpu::Context::create(gpu::ContextDesc{});
    if (!ctx) {
        SKIP("no GPU adapter available: " << ctx.error().message);
    }
    return std::move(*ctx);
}

std::size_t differing(const gpu::Image8& a, const gpu::Image8& b) {
    REQUIRE(a.rgba.size() == b.rgba.size());
    std::size_t n = 0;
    for (std::size_t i = 0; i + 3 < a.rgba.size(); i += 4) {
        n += a.rgba[i] != b.rgba[i] || a.rgba[i + 1] != b.rgba[i + 1] || a.rgba[i + 2] != b.rgba[i + 2] ? 1u : 0u;
    }
    return n;
}

// The largest change of any channel of any pixel, in the 255 steps of the picture.
int largestChange(const gpu::Image8& a, const gpu::Image8& b) {
    REQUIRE(a.rgba.size() == b.rgba.size());
    int most = 0;
    for (std::size_t i = 0; i < a.rgba.size(); ++i) {
        most = std::max(most, i % 4 == 3 ? 0 : std::abs(static_cast<int>(a.rgba[i]) - static_cast<int>(b.rgba[i])));
    }
    return most;
}

void dump(const char* name, const gpu::Image8& image) {
    if (const char* dir = std::getenv("AVGEN_EFFECT_DUMP"); dir != nullptr && *dir != '\0') {
        std::error_code ec;
        fs::create_directories(dir, ec);
        static_cast<void>(assets::writePng(fs::path(dir) / (std::string("marks-") + name + ".png"), image.width, image.height, image.rgba));
    }
}

// A floor, a bridge over it and a ramp up to the bridge.
json yard() {
    const auto box = [](const char* name, json position, json size, json rotation = {0, 0, 0}) {
        return json{{"name", name}, {"kind", "procedural"}, {"procedural", {{"source", {{"kind", "box"}, {"size", size}}}, {"distribution", {{"kind", "single"}}}}}, {"position", position}, {"rotation", rotation},
                    {"material", {{"baseColor", {0.7, 0.72, 0.75}}, {"roughness", 0.8}}}};
    };
    return {{"format", "avgen-scene"},
            {"version", 1},
            {"name", "yard"},
            {"nodes", {box("floor", {0, -0.1, 0}, {30, 0.2, 30}), box("bridge", {0, 1.9, 0}, {8, 0.2, 2.4}), box("ramp", {-7.4, 0.86, 0}, {7.2, 0.2, 2.4}, {0, 0, 0.27925})}},
            {"camera", {{"mode", 1}, {"position", {1.0, 4.6, 7.5}}, {"target", {-1.0, 0.8, 0.0}}, {"fov", 50.0}, {"orbitSpeed", 0.0}}},
            {"lights", {{{"name", "key"}, {"type", "directional"}, {"direction", {0.7, -0.45, -0.45}}, {"intensity", 3.0}}}},
            {"environment", {{"background", {0.3, 0.35, 0.45}}, {"skybox", false}}}};
}

struct Drawn {
    std::unique_ptr<gpu::Context> ctx = makeContext();
    gpu::ShaderLibrary shaders{*ctx, {fs::path(AVGEN_SHADER_SOURCE_DIR)}};
    rendering::SceneRenderer renderer{*ctx, shaders};
    params::ParameterSet params;
    params::Modulator modulator;
    std::unique_ptr<assets::AssetRegistry> registry = std::make_unique<assets::AssetRegistry>(test::contacts::scratch());
    signals::SignalBus bus;
    std::unique_ptr<scene::Composition> comp;

    explicit Drawn(const json& doc = yard()) {
        const auto ready = renderer.init();
        INFO((ready ? std::string{} : ready.error().message));
        REQUIRE(ready.has_value());
        auto loaded = scene::Composition::fromJson(doc, *registry);
        INFO((loaded ? std::string{} : loaded.error().message));
        REQUIRE(loaded.has_value());
        comp = std::move(*loaded);
        comp->attach(params, modulator);
        comp->setViewport(kW, kH);
        comp->scene().detailLimits = scene::DetailLimits::offlineDefault();
        tick(0);
    }
    void tick(long long frame, bool landing = false) {
        FrameTime time;
        time.renderTime = static_cast<double>(frame) / 60.0;
        time.deltaTime = frame == 0 || landing ? 0.0 : 1.0 / 60.0;
        time.frameIndex = static_cast<std::uint64_t>(frame);
        params.resetFinals();
        comp->updateBehaviour(time, bus);
        comp->update(time);
    }
    scene::Scene& scene() { return comp->scene(); }
    gpu::Image8 draw() {
        FrameTime time;
        time.deltaTime = 1.0 / 60.0;
        renderer.resetTemporalHistory();
        auto image = renderer.renderToImage(scene(), time, kW, kH);
        REQUIRE(image.has_value());
        return std::move(*image);
    }
};

scene::ContactMark print(glm::vec3 at, std::uint32_t storey = 0) {
    scene::ContactMark m;
    m.at = at;
    m.length = 0.5f;
    m.width = 0.24f;
    m.depth = 0.06f;
    m.rim = 0.02f;
    m.storey = storey;
    return m;
}

} // namespace

TEST_CASE("the mark maps are the same in any order and from any camera", "[gpu][contact][adr3247]") {
    Drawn d;
    std::vector<scene::ContactMark>& marks = d.scene().answers.marks;
    for (int i = 0; i < 300; ++i) {
        scene::ContactMark m = print({std::fmod(static_cast<float>(i) * 0.737f, 9.0f) - 4.5f, 0.0f, std::fmod(static_cast<float>(i) * 0.411f, 5.0f) - 2.5f});
        m.along = glm::normalize(glm::vec2(std::sin(static_cast<float>(i)), std::cos(static_cast<float>(i))));
        m.shape = static_cast<std::uint32_t>(i % 4);
        m.stain = 0.4f;
        marks.push_back(m);
    }
    const gpu::Image8 one = d.draw();
    CHECK(d.renderer.stats().contactMarks == 300);
    dump("many", one);
    std::reverse(marks.begin(), marks.end());
    std::swap(marks[10], marks[200]);
    CHECK(differing(d.draw(), one) == 0);
}

TEST_CASE("a mark shows in the ground it was made in, and not over or under it", "[gpu][contact][adr3247]") {
    Drawn d;
    const gpu::Image8 none = d.draw();
    CHECK(d.renderer.stats().contactMarks == 0);
    const auto with = [&](std::vector<scene::ContactMark> marks, const char* name) {
        d.scene().answers.marks = std::move(marks);
        const gpu::Image8 image = d.draw();
        dump(name, image);
        return image;
    };
    const gpu::Image8 floor = with({print({2.0f, 0.0f, 3.0f})}, "floor");
    CHECK(differing(floor, none) > 100);
    CHECK(differing(with({print({2.0f, -1.0f, 3.0f})}, "under"), none) == 0);
    // On the bridge, and on the floor under the very same place: each shows as if the other were not there.
    std::vector<scene::ContactMark> bridge, below, ramp;
    for (int i = 0; i < 6; ++i) {
        bridge.push_back(print({-2.5f + static_cast<float>(i), 2.0f, 0.3f}));
        below.push_back(print({-2.5f + static_cast<float>(i), 0.0f, 0.3f}));
        const float along = -10.4f + static_cast<float>(i);
        scene::ContactMark m = print({along, 0.96f + (along + 7.4f) * 0.28675f + 0.004f, 0.2f});
        m.normal = glm::normalize(glm::vec3(-0.28675f, 1.0f, 0.0f));
        m.along = {1.0f, 0.0f};
        ramp.push_back(m);
    }
    const gpu::Image8 onBridge = with(bridge, "bridge");
    const std::size_t seen = differing(onBridge, none);
    CHECK(seen > 200);
    std::vector<scene::ContactMark> both = bridge;
    for (scene::ContactMark m : below) {
        m.storey = 1;
        both.push_back(m);
    }
    const gpu::Image8 two = with(both, "both");
    // The bridge hides the floor beneath from here, so what is marked there changes nothing on the bridge.
    std::size_t lost = 0, kept = 0;
    for (std::size_t i = 0; i + 3 < none.rgba.size(); i += 4) {
        const auto same = [&](const gpu::Image8& a, const gpu::Image8& b) { return std::equal(a.rgba.begin() + static_cast<std::ptrdiff_t>(i), a.rgba.begin() + static_cast<std::ptrdiff_t>(i) + 3, b.rgba.begin() + static_cast<std::ptrdiff_t>(i)); };
        if (!same(onBridge, none)) {
            same(two, onBridge) ? ++kept : ++lost;
        }
    }
    INFO(kept << " kept, " << lost << " changed");
    CHECK(lost * 50 < kept);
    CHECK(differing(with(ramp, "ramp"), none) > 200);
    // And taking them away leaves nothing behind.
    CHECK(differing(with({}, "none"), none) == 0);
}

TEST_CASE("prints and trails are in the picture the same after a play and a seek, and on no character or plant",
          "[gpu][contact][seek][determinism][adr3247]") {
    json doc = test::contacts::ruledClearing();
    doc["contacts"] = json::parse(R"json({"rules": [
        {"name": "prints", "when": {"kind": "foot", "with": "ground"}, "do": [{"mark": {"depth": 0.06, "rim": 0.012, "wet": 0.6, "stain": 0.3, "color": [0.9, 0.2, 0.1]}}]},
        {"name": "trail", "do": [{"mark": {"shape": "trail", "depth": 0.03, "flatten": 0.7}}]}]})json");
    Drawn play(doc), sought(doc);
    constexpr long long kAt = 420;
    for (long long f = 1; f <= kAt; ++f) {
        play.tick(f);
    }
    scene::Scene& scene = play.scene();
    REQUIRE(scene.answers.marks.size() > 20);
    scene.presses.before = scene.presses.now; // a landing has no motion, and the picture is what is compared
    const gpu::Image8 played = play.draw();
    dump("played", played);
    sought.comp->seekWithDirector(static_cast<double>(kAt) / 60.0, sought.params, entity::SeekBudget{.rate = 60.0}, 1.0 / 60.0);
    sought.tick(kAt, true);
    CHECK(differing(sought.draw(), played) == 0);

    // Marks all over, at each height a body or a plant has; `away` metres to the side of all that is there.
    const auto marked = [&](float height, float away) {
        std::vector<scene::ContactMark> over;
        for (int i = 0; i < 3000; ++i) {
            const auto part = [&](float by) { return glm::fract(static_cast<float>(i) * by) - 0.5f; };
            scene::ContactMark m = print({part(0.754877f) * 14.0f + away, height, part(0.569840f) * 14.0f});
            m.stain = 1.0f;
            m.color = {1.0f, 0.0f, 0.0f};
            over.push_back(m);
        }
        scene.answers.marks = std::move(over);
        gpu::Image8 image = play.draw();
        CHECK(play.renderer.stats().contactMarks == 3000);
        dump(away > 0.0f ? "away" : height > 0.0f ? "over" : "under", image);
        return image;
    };
    const auto unmarked = [&] {
        scene.answers.marks.clear();
        return play.draw();
    };
    CHECK(differing(marked(0.0f, 0.0f), unmarked()) > 1000);
    std::size_t ground = 0;
    for (scene::Entity& e : scene.entities) { // without the ground, characters and plants are left
        const bool takes = !e.unmarked;
        CHECK((e.rig == scene::kInvalidRig || !takes));
        e.visible = e.visible && !takes;
        ground += takes ? 1u : 0u;
    }
    CHECK(ground > 0);
    CHECK(ground < scene.entities.size());
    // Once anything is marked anywhere, a surface with a normal map has its normal made one long once more, and the last digit of that can
    // turn a value to the next of the 255. So the marks here are held against marks that are nowhere near, and there nothing at all may
    // differ; and those against none, where no value may move by more than that one step.
    const gpu::Image8 away = marked(0.0f, 60.0f);
    CHECK(largestChange(away, unmarked()) <= 1);
    for (const float height : {0.0f, 0.4f, 0.8f, 1.2f, 1.6f}) {
        const gpu::Image8 here = marked(height, 0.0f);
        INFO(height << " m up, the largest change " << largestChange(here, away) << " of 255");
        CHECK(differing(here, away) == 0);
    }
}

TEST_CASE("a scene without a mark rule makes no mark maps, however much is touched in it", "[gpu][contact][adr3247]") {
    json marked = test::contacts::ruledClearing();
    marked["contacts"] = json::parse(R"json({"rules": [{"name": "prints", "when": {"kind": "foot", "with": "ground"}, "do": [{"mark": {}}]}]})json");
    for (const bool marks : {false, true}) {
        INFO((marks ? "with a mark rule" : "with other rules"));
        Drawn d(marks ? marked : test::contacts::ruledClearing());
        std::size_t answered = 0;
        for (long long f = 1; f <= 300; ++f) {
            d.tick(f);
            answered += d.scene().answers.glows.size() + d.scene().answers.marks.size();
            if (f % 60 == 0) {
                static_cast<void>(d.draw());
            }
        }
        CHECK(answered > 0);
        CHECK((d.renderer.stats().contactMarkBytes > 0) == marks);
    }
}

// Hidden: a reading, not a check.
TEST_CASE("what the mark maps cost", "[.][mark-cost][gpu]") {
    Drawn d;
    struct Arm {
        int count;
        float near; // metres across that half of them lie in
        const char* what;
    };
    for (const Arm& arm : {Arm{0, 12.0f, "none"}, Arm{1, 12.0f, "one"}, Arm{4096, 12.0f, "half close by"}, Arm{16384, 12.0f, "half close by"},
                           Arm{16384, 48.0f, "half within 48 m"}, Arm{16384, 180.0f, "spread out"}}) {
        const int count = arm.count;
        std::vector<scene::ContactMark>& marks = d.scene().answers.marks;
        marks.clear();
        for (int i = 0; i < count; ++i) { // half of them close by, the rest over the widest map
            const float wide = i % 2 == 0 ? arm.near : 180.0f;
            const auto part = [&](float by) { return (glm::fract(static_cast<float>(i) * by) - 0.5f) * wide; };
            marks.push_back(print({part(0.754877f), 0.0f, part(0.569840f)}));
        }
        std::vector<double> maps, frames, packs;
        std::uint64_t last = 0;
        for (int f = 0; f < 240; ++f) {
            FrameTime time;
            time.deltaTime = 1.0 / 60.0;
            time.renderTime = f / 60.0;
            time.frameIndex = static_cast<std::uint64_t>(f);
            REQUIRE(d.renderer.renderFrame(d.scene(), time, 1920, 1080).has_value());
            const gpu::FrameTimeline& t = d.renderer.timeline();
            if (f > 40 && t.completedFrames() != last) {
                last = t.completedFrames();
                maps.push_back(std::max(t.msFor("contactmarks"), 0.0));
                frames.push_back(t.frameMs());
            }
            rendering::PackedMarks packed;
            const auto from = std::chrono::steady_clock::now();
            rendering::packMarks(marks, {}, 1.0f, packed);
            packs.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count());
        }
        const auto median = [](std::vector<double>& v) {
            std::sort(v.begin(), v.end());
            return v.empty() ? -1.0 : v[v.size() / 2];
        };
        std::cout << count << " marks, " << arm.what << ": maps " << median(maps) << " ms, whole frame " << median(frames) << " ms of GPU; packing " << median(packs)
                  << " ms of CPU\n";
    }
}
