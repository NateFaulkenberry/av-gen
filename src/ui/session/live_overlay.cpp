#include "ui/session/live_overlay.hpp"

#include <string>

namespace avgen::ui::session {

namespace {

struct Verdict {
    LiveTier tier = LiveTier::Safe;
    std::string_view why;
};

Verdict decide(const ToolId& tool) {
    for (const LiveTierRow& r : kLiveTierByName) {
        if (r.tool == tool.name) {
            return {r.tier, r.why};
        }
    }
    if (tool.readOnly && tool.execClass == ExecClass::Read) {
        return {}; // reads stay available
    }
    if (tool.execClass == ExecClass::Job) {
        return {LiveTier::Never, "a job competes with the live frame for the GPU"};
    }
    if (tool.execClass == ExecClass::Structural) {
        return {LiveTier::Never, "a structural edit rebuilds the scene, which stalls the live frame"};
    }
    if (tool.domain == "project" && !tool.readOnly) {
        return {LiveTier::Never, "a project call replaces or rewrites the show's project"};
    }
    if (tool.mutatesProject && (tool.execClass == ExecClass::Instant || tool.execClass == ExecClass::Rebind)) {
        return {LiveTier::Paused, "each edit costs a whole-document snapshot, which stalls the live frame"};
    }
    return {};
}

} // namespace

LiveTier liveTier(const ToolId& tool) { return decide(tool).tier; }

std::string_view liveTierWhy(const ToolId& tool) { return decide(tool).why; }

bool gatedDuringShow(const ToolId& tool) { return decide(tool).tier != LiveTier::Safe; }

std::optional<Gate> liveOverlay(const ToolId& tool, bool showActive) {
    if (!showActive) {
        return std::nullopt;
    }
    const Verdict v = decide(tool);
    if (v.tier == LiveTier::Safe) {
        return std::nullopt;
    }
    return Gate{GateState::Busy, "Not during a show: " + std::string(v.why), "Waits for the show to stop"};
}

} // namespace avgen::ui::session
