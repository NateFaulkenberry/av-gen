// A click on a thing that a hand has (ADR-3254): the picture is asked what is under the pointer, as Studio asks it.

#include "app/viewport_pick.hpp"
#include "core/log.hpp"
#include "gpu/context.hpp"
#include "gpu/shader_library.hpp"
#include "rendering/scene_renderer.hpp"
#include "scene/scene_types.hpp"
#include "support/carrying.hpp"

using namespace avgen;
using namespace avgen::testsupport::carrying;

TEST_CASE("a click finds a carried thing where it is drawn, and not where it was", "[viewport][pick][contact][adr3254]") {
    auto context = gpu::Context::create(gpu::ContextDesc{});
    if (!context) {
        SKIP("no GPU adapter available: " << context.error().message);
    }
    gpu::ShaderLibrary shaders(**context, {fs::path(AVGEN_SHADER_SOURCE_DIR)});
    rendering::SceneRenderer renderer(**context, shaders);
    REQUIRE(renderer.init().has_value());
    constexpr std::uint32_t kWidth = 640;
    constexpr std::uint32_t kHeight = 360;

    Scene s;
    s.floor = 0.0;
    Show show(s);
    show.draw(0);
    const glm::vec3 authored = show.place().position;
    // The node under a point of the world, seen from in front of it.
    const auto clicked = [&](const glm::vec3& at) {
        scene::Scene seen = show.comp().scene();
        seen.camera.target = at;
        seen.camera.position = at + glm::vec3(0.3f, 1.6f, 2.0f);
        seen.camera.nearPlane = 0.05f;
        const FrameTime time{static_cast<double>(show.next - 1) / show.fps, 1.0 / show.fps, static_cast<std::uint64_t>(show.next - 1)};
        REQUIRE(renderer.renderFrame(seen, time, kWidth, kHeight).has_value());
        app::PickView view;
        view.size = {kWidth, kHeight};
        const float aspect = static_cast<float>(kWidth) / static_cast<float>(kHeight);
        view.invViewProj = glm::inverse(seen.camera.projection(aspect) * seen.camera.view());
        view.cameraPosition = seen.camera.position;
        view.cameraForward = glm::normalize(seen.camera.target - seen.camera.position);
        const auto hit = app::pickAt(**context, renderer.identifierTexture(), renderer.linearDepthTexture(), view, {kWidth / 2, kHeight / 2});
        REQUIRE(hit.has_value());
        if (!hit->hit) {
            return std::string("nothing");
        }
        const std::uint32_t index = scene::pickIndexOf(hit->objectId);
        const scene::CompositionNode* const node =
            scene::pickSpaceOf(hit->objectId) == scene::PickSpace::Procedural ? show.comp().nodeForProcedural(index) : show.comp().nodeForEntity(index);
        return node != nullptr ? node->name : std::string("no node");
    };
    CHECK(clicked(authored) == "box");
    for (const double at : {2.3, 2.9, 4.0}) { // in the hand, and where it was left
        show.playTo(at);
        INFO("at " << at);
        CHECK(clicked(show.place().position) == "box");
        CHECK(clicked(authored) != "box");
    }
}
