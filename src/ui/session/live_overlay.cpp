#include "ui/session/live_overlay.hpp"

#include <string>

namespace avgen::ui::session {

namespace {

std::optional<std::string_view> whyGated(const ToolId& tool) {
    for (const LiveRefusal& r : kLiveRefusedByName) {
        if (r.tool == tool.name) {
            return r.why;
        }
    }
    if (tool.readOnly && tool.execClass == ExecClass::Read) {
        return std::nullopt; // reads stay available
    }
    if (tool.execClass == ExecClass::Job) {
        return "a job competes with the live frame for the GPU";
    }
    if (tool.execClass == ExecClass::Structural) {
        return "a structural edit rebuilds the scene, which stalls the live frame";
    }
    if (tool.domain == "project" && !tool.readOnly) {
        return "a project call replaces or rewrites the show's project";
    }
    return std::nullopt;
}

} // namespace

bool gatedDuringShow(const ToolId& tool) { return whyGated(tool).has_value(); }

std::optional<Gate> liveOverlay(const ToolId& tool, bool showActive) {
    if (!showActive) {
        return std::nullopt;
    }
    const auto why = whyGated(tool);
    if (!why) {
        return std::nullopt;
    }
    return Gate{GateState::Busy, "Not during a show: " + std::string(*why), "try again when the show stops"};
}

} // namespace avgen::ui::session
