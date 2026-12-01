#include "ui/workspace/create_claude.hpp"

#include "ai/control_plane.hpp"

// This build's control plane predates U-20: no Paused state, no summary, no usage. Every answer is "nothing".

namespace avgen::ui::workspace::claude {

bool bound() { return false; }

std::optional<Pause> pauseOf(const ai::AgentTask& /*task*/) { return std::nullopt; }

bool contextSummarised(const ai::AgentTask& /*task*/) { return false; }

std::string activeAccount(const ai::ControlPlane& /*plane*/) { return {}; }

bool resume(ai::ControlPlane& /*plane*/) { return false; }

bool stop(ai::ControlPlane& /*plane*/, bool /*keepChanges*/) { return false; }

std::optional<Usage> usage(const ai::ControlPlane* /*plane*/, const std::filesystem::path& /*prefsDir*/,
                           const std::string& /*account*/) {
    return std::nullopt;
}

} // namespace avgen::ui::workspace::claude
