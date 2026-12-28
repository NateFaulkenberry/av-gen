// The CPU half of an offline render (app/offline_engine.hpp): no GPU, so the CPU tests and a rehearsal
// (ADR-3360) link it on its own.

#include "graph/detail.hpp"
#include "app/offline_engine.hpp"

#include "app/engine.hpp"
#include "core/log.hpp"
#include "graph/detail.hpp"

namespace avgen::app {

namespace fs = std::filesystem;

Result<std::unique_ptr<Engine>> makeOfflineRenderEngine(const fs::path& projectFile) {
    graph::detail::PrivateSourceDirectory ownGraphFolder; // ADR-3356: what this load sets is this thread's, not the open project's
    auto offline = std::make_unique<Engine>(EngineMode::Offline);
    offline->setLiveControl(false); // a render is a pure function of its file, not of the OSC port
    if (auto r = offline->loadProject(projectFile); !r) {
        return std::unexpected(r.error());
    }
    // ADR-1288: a render of the default scene in place of the project's is not a render of the project. It
    // used to write every frame and exit 0, which made a broken scene file look like a finished deliverable.
    if (auto r = offline->requireProjectScene(); !r) {
        return std::unexpected(r.error());
    }
    for (const auto& w : offline->projectWarnings()) {
        log::warn("render project: {}", w);
    }
    return offline;
}

} // namespace avgen::app
