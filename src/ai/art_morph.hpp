#pragma once

// The art lane's morph-target helpers for Blender. A bending shape -- a waving flag, cloth, a growth, any mesh that
// deforms without changing its points -- reaches the engine as glTF morph targets and a `weights` clip:
//
//   - `avgen_import_point_cache` turns Houdini's point cache (avgen_export_point_cache in the Houdini prelude: a rest
//     OBJ, every frame's point positions, a JSON header) into shape keys: the frames compressed to a few key shapes
//     that linear interpolation between neighbours reproduces within a tolerance, keyed so that exactly the two keys
//     either side of a moment are on;
//   - `avgen_export_morph` exports a mesh whose shape keys were authored in Blender, with their animation.
//
// Both write art/out/<asset>.glb and check it. Kept apart from the prelude itself (art_lane.cpp), which only includes
// this text.

#include <string>

namespace avgen::ai {

// The helpers' Python source, ending in a newline. Pure: no paths, no I/O of their own beyond the files they are given.
[[nodiscard]] const std::string& morphBlenderHelpers();

} // namespace avgen::ai
