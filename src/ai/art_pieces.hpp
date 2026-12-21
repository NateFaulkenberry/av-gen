#pragma once

// ADR-3149: the art lane's rigid-pieces helper for Blender. Houdini writes moving rigid pieces (an RBD fracture,
// debris, tumbling blocks) as a rest OBJ with a group per piece and a .motion.json (avgen_export_pieces in the Houdini
// prelude); `avgen_import_pieces` here turns them into a skinned GLB, one joint per piece and one clip, which the
// engine plays as any rigged model. Kept apart from the prelude itself (art_lane.cpp), which only includes this text.

#include <string>

namespace avgen::ai {

// The helper's Python source, ending in a newline. Pure: no paths, no I/O of its own beyond the files it is given.
[[nodiscard]] const std::string& piecesBlenderHelpers();

} // namespace avgen::ai
