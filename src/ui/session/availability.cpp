#include "ui/session/availability.hpp"

#include "api/session.hpp"
#include "ui/session/tool_ids.gen.hpp"

namespace avgen::ui::session {

std::vector<std::string> unsupportedTools(const api::Session& session) {
    std::vector<std::string> out;
    for (const ToolId& t : tool::kAll) {
        if (session.tools().find(t.name) == nullptr) {
            out.emplace_back(t.name);
        }
    }
    return out;
}

AvailabilityCache::AvailabilityCache(const api::Session& session) {
    for (const ai::Tool* t : session.tools().all()) {
        supported_.insert(t->definition.name);
    }
}

bool AvailabilityCache::refresh(const SessionInfoView& info, std::uint64_t generation) {
    busy_.clear();
    const Key key{info.show.active, info.project.state, info.revisions.project, info.revisions.scene, generation};
    if (key_ && *key_ == key) {
        return false;
    }
    key_ = key;
    unavailable_.clear();
    denied_.clear();
    for (const ToolReason& r : info.tools.unavailable) {
        unavailable_[r.name] = r.reason;
    }
    for (const ToolReason& r : info.tools.notPermitted) {
        denied_[r.name] = r.reason;
    }
    showActive_ = info.show.active;
    ++built_;
    return true;
}

ToolFacts AvailabilityCache::facts(const ToolId& tool) const {
    ToolFacts f;
    f.supported = supported_.contains(tool.name);
    if (const auto it = unavailable_.find(tool.name); it != unavailable_.end()) {
        f.available = false;
        f.unavailableReason = it->second;
    }
    if (const auto it = denied_.find(tool.name); it != denied_.end()) {
        f.permitted = false;
        f.deniedReason = it->second;
    }
    return f;
}

namespace {

// ADR-2418 (F-12): while a show runs the UI gates its own controls (Studio's session is exempt from the engine's
// policy) from the tool's catalogue tier. A refused call is never queued.
std::optional<Gate> showGate(const ToolId& tool, bool showActive, std::string_view liveArgument) {
    if (!showActive || tool.tierFor(liveArgument) == LiveTier::Safe) {
        return std::nullopt;
    }
    return Gate{GateState::Busy, "Not during a show: " + std::string(tool.whyFor(liveArgument)),
                "Waits for the show to stop"};
}

} // namespace

Gate AvailabilityCache::gate(const ToolId& tool, std::string_view liveArgument) const {
    std::optional<BusyMark> busy;
    if (const auto it = busy_.find(tool.name); it != busy_.end()) {
        busy = it->second;
    }
    return gateFor(facts(tool), busy, showGate(tool, showActive_, liveArgument));
}

Gate AvailabilityCache::gate(std::span<const ToolId> tools) const {
    std::vector<Gate> gates;
    gates.reserve(tools.size());
    for (const ToolId& t : tools) {
        gates.push_back(gate(t));
    }
    return combine(gates);
}

Gate AvailabilityCache::gateByName(std::string_view name) const {
    for (const ToolId& t : tool::kAll) {
        if (t.name == name) {
            return gate(t);
        }
    }
    if (!supported_.contains(name)) {
        return Gate{GateState::Hidden, "not in this build", {}};
    }
    // Registered but not in the generated header: the header is stale (the drift test fails). The engine's answers
    // still apply.
    const ToolId unknown{.name = name, .domain = name.substr(0, name.find('.'))};
    return gate(unknown);
}

void AvailabilityCache::noteBusy(const ToolId& tool, const ai::ToolError& error) {
    if (error.code != ai::ToolErrorCode::Busy) {
        return;
    }
    busy_[std::string(tool.name)] = BusyMark{error.message, error.recovery};
}

} // namespace avgen::ui::session
