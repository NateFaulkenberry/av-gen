// INVESTIGATION (115, Agent 4's finding): render play != seek inside the crowd's screen box though the crowd's
// STATE hashes equal. Compares, at the same t, after a 30 fps play and after a seek: node finals, the rig's
// player (state, start, speed, fade) and the palette. Hidden: it prints, it does not gate.
#include "assets/asset_registry.hpp"
#include "params/modulation.hpp"
#include "params/parameter_set.hpp"
#include "scene/composition.hpp"
#include "signals/signal_bus.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>

using namespace avgen;
namespace fs = std::filesystem;

namespace {
struct Lab {
    params::ParameterSet parameters;
    params::Modulator modulator;
    std::unique_ptr<scene::Composition> composition;
};
std::unique_ptr<Lab> load(bool offlineDetail) {
    const fs::path dir = fs::path(AVGEN_SOURCE_DIR) / "examples" / "labs" / "crowd";
    std::ifstream in(dir / "e01-flat-plaza.scene.json");
    nlohmann::json doc = nlohmann::json::parse(in);
    if (offlineDetail) { // every rig posed every frame: the distance rate (farHz on a grid) out of the picture
        for (auto& n : doc["nodes"]) {
            if (n.contains("animation")) {
                n["animation"]["nearDistance"] = 1e6;
            }
        }
    }
    assets::AssetRegistry registry{dir};
    auto loaded = scene::Composition::fromJson(doc, registry);
    REQUIRE(loaded.has_value());
    auto lab = std::make_unique<Lab>();
    lab->composition = std::move(*loaded);
    lab->composition->attach(lab->parameters, lab->modulator);
    lab->composition->setViewport(960, 540);
    return lab;
}
void frame(Lab& lab, double t, double dt, std::uint64_t f) {
    signals::SignalBus bus;
    FrameTime time;
    time.frameIndex = f;
    time.renderTime = t;
    time.deltaTime = dt;
    lab.parameters.resetFinals();
    lab.composition->updateBehaviour(time, bus);
    lab.composition->update(time);
}
} // namespace

TEST_CASE("INVESTIGATE crowd play vs seek drawn pose", "[.investigate][crowd]") {
    for (const bool offline : {false, true}) {
        const int frames = 30 * 6; // t = 6 s at 30 fps
        const double t = frames / 30.0;
        auto play = load(offline);
        for (int f = 0; f <= frames; ++f) {
            frame(*play, f / 30.0, f == 0 ? 0.0 : 1.0 / 30.0, static_cast<std::uint64_t>(f));
        }
        auto seek = load(offline);
        frame(*seek, 0.0, 0.0, 0); // a load's first frame
        seek->composition->seekWithDirector(t, seek->parameters, entity::SeekBudget{}, 1.0 / 60.0, nullptr);
        frame(*seek, t, 0.0, 1);
        const auto& a = play->composition->navigatedCrowd();
        const auto& b = seek->composition->navigatedCrowd();
        std::printf("[%s] crowd state equal: %d\n", offline ? "every frame posed" : "authored rates", a.stateHash() == b.stateHash());
        int differ = 0;
        for (std::size_t i = 0; i < a.size(); ++i) {
            const std::string& node = a.agents()[i].node;
            const auto* na = play->composition->findNode(node);
            const auto* nb = seek->composition->findNode(node);
            const auto& ra = play->composition->scene().rigs[na->rigs.front()];
            const auto& rb = seek->composition->scene().rigs[nb->rigs.front()];
            const bool pal = ra.palette == rb.palette;
            const glm::vec3 pa = play->composition->nodeWorldTransform(*na).position;
            const glm::vec3 pb = seek->composition->nodeWorldTransform(*nb).position;
            if (!pal || pa != pb) {
                if (++differ <= 6) {
                    std::printf("  %s: pos equal %d | play state %s start %.6f speed %.4f fading '%s' w %.3f stateT %.4f paletteT %.4f | "
                                "seek state %s start %.6f speed %.4f fading '%s' w %.3f stateT %.4f paletteT %.4f\n",
                                node.c_str(), pa == pb, std::string(ra.player.currentState()).c_str(), ra.player.currentStart(),
                                static_cast<double>(ra.player.currentSpeed()), std::string(ra.player.fadingState()).c_str(),
                                static_cast<double>(ra.player.blendWeight(t)), static_cast<double>(ra.player.stateTime(ra.clips, t)),
                                ra.paletteTime, std::string(rb.player.currentState()).c_str(), rb.player.currentStart(),
                                static_cast<double>(rb.player.currentSpeed()), std::string(rb.player.fadingState()).c_str(),
                                static_cast<double>(rb.player.blendWeight(t)), static_cast<double>(rb.player.stateTime(rb.clips, t)),
                                rb.paletteTime);
                }
            }
        }
        std::printf("[%s] agents whose palette or position differ: %d of %zu\n", offline ? "every frame posed" : "authored rates", differ,
                    a.size());
    }
}
