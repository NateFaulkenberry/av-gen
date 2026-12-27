#pragma once

// The CPU half every offline render starts with, apart from the GPU half (app/offline_render.hpp) so that what draws
// nothing can load the same engine.

#include "core/error.hpp"

#include <filesystem>
#include <memory>

namespace avgen::app {

class Engine;

// The four steps: an Offline engine, `setLiveControl(false)`, `loadProject(projectFile)`, `requireProjectScene()`;
// the project's warnings are logged.
[[nodiscard]] Result<std::unique_ptr<Engine>> makeOfflineRenderEngine(const std::filesystem::path& projectFile);

} // namespace avgen::app
