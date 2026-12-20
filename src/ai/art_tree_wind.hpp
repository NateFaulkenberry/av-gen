#pragma once

// The art lane's tree-wind helpers for Blender: Python the prelude defines before the art agent's script runs, so a
// script can give a tree it built a wind skeleton (`avgen_add_wind_rig`) and export it skinned
// (`avgen_export_wind_tree`). A hero tree exported this way has its limbs moved by the engine's spring physics when its
// node carries a `limbs` block. Kept apart from the prelude itself (art_lane.cpp), which only includes this text.

#include <string>

namespace avgen::ai {

// The helpers' Python source, ending in a newline. Pure: no paths, no I/O; it reads AVGEN_OUT from the prelude.
[[nodiscard]] const std::string& treeWindBlenderHelpers();

} // namespace avgen::ai
