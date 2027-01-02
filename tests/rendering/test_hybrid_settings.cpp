// ADR-2881: `--hybrid` took no camera. `--camera` and `--camera-pose` were parsed and then dropped, so every hybrid frame
// went through the film's camera while the command line said otherwise; `--render` copies the camera into its settings.

#include "app/application.hpp"
#include "app/hybrid_cli.hpp"

#include <catch2/catch_test_macros.hpp>

using namespace avgen::app;

TEST_CASE("hybrid: the render settings carry the command line's camera", "[gpu][app][hybrid][adr2881]") {
    const float eye[3] = {135.5f, 121.7f, 28.0f};
    const float aim[3] = {146.8f, 124.6f, 37.0f};
    AppOptions options;
    options.hybrid = "out.png"; // always given when the command runs; unset, it was read as whatever the memory held
    options.camera = RenderCamera::pose(eye, aim, 50.0f);
    const RenderSettings settings = hybridRenderSettings(options, RenderSettings{}, 0.0);
    CHECK_FALSE(settings.camera.film());
    CHECK(settings.camera == options.camera);

    AppOptions plain;
    plain.hybrid = "out.png";
    CHECK(hybridRenderSettings(plain, RenderSettings{}, 0.0).camera.film());
}

TEST_CASE("hybrid: the range is --range, else one frame at --pt-seconds, else the trace block's time",
          "[gpu][app][hybrid][adr2881]") {
    AppOptions options;
    options.hybrid = "out.png";
    options.ptSeconds = 3.0;
    RenderSettings base;
    base.fps = 30.0;
    const RenderSettings one = hybridRenderSettings(options, base, 9.0);
    CHECK(one.startSeconds == 3.0);
    CHECK(one.supersample == 1.0f);
    options.rangeStart = 1.0;
    options.rangeEnd = 2.0;
    const RenderSettings range = hybridRenderSettings(options, base, 9.0);
    CHECK(range.startSeconds == 1.0);
    CHECK(range.endSeconds == 2.0);
}
