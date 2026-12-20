#pragma once

// camera.set_path and camera.check_route (api/camera_route_tools.cpp): a camera route built from points and checked
// against the scene's models, scatter and ground.

namespace avgen::ai {
class ToolRegistry;
}

namespace avgen::api {

void registerCameraRouteTools(ai::ToolRegistry& registry);

} // namespace avgen::api
