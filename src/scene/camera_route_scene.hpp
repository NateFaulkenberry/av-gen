#pragma once

// The boxes a composition offers camera.check_route: model parts and scatter instances (see camera_route.hpp).

#include "scene/camera_route.hpp"

#include <string>
#include <vector>

namespace avgen::scene {

class Composition;

// Every visible model part and every instance of every procedural/scatter layer in the flattened scene, except terrain
// (a surface, queried for height) and any whose node or layer name is in `ignore`. The composition must have been built
// (Engine::settle).
[[nodiscard]] route::ObstacleSet collectRouteObstacles(const Composition& composition, const std::vector<std::string>& ignore);

} // namespace avgen::scene
