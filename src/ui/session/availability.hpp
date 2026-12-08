#pragma once

// `AvailabilityCache`: ToolId -> Gate, from the engine's own answers (ADR-2263; plan section 7.2, A4 section 5.3).
//
// `session.info` already reports, for every tool, whether this session may call it now (`tools.unavailable[]`) and
// whether its permissions allow it (`tools.notPermitted[]`), each with the reason. The cache rebuilds its table from
// the poller's view only when something that can change those answers moves -- the show, the project state, the
// revisions or the open project -- never per frame. A control asks `gate(tool)`, which adds the show tier (the tool's
// catalogue `liveShow`, ADR-2418) and any BUSY the tool returned since the last info tick, through the pure `gateFor`.
//
// "Supported" is this build's registry: a ToolId the generated header names but the session does not register is
// Hidden (and `unsupportedTools` lists them at start-up, which should always be empty: the header is generated
// from the same registry).

#include "ui/session/gates.hpp"
#include "ui/session/tool_id.hpp"
#include "ui/session/views.hpp"

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

namespace avgen::api {
class Session;
}

namespace avgen::ui::session {

// Every generated ToolId the session's registry does not have. Empty when Studio and the engine are one build.
[[nodiscard]] std::vector<std::string> unsupportedTools(const api::Session& session);

class AvailabilityCache {
public:
    AvailabilityCache() = default;
    // The supported set: the session's registry (or, for a test, a list).
    explicit AvailabilityCache(const api::Session& session);
    explicit AvailabilityCache(std::set<std::string, std::less<>> supported) : supported_(std::move(supported)) {}

    // A new info arrived. Clears the BUSY marks (the race is over: the next answer is the engine's). Rebuilds the
    // table when the key moved, and returns true then.
    bool refresh(const SessionInfoView& info, std::uint64_t generation);

    [[nodiscard]] ToolFacts facts(const ToolId& tool) const;
    // `liveArgument` is the value of the tool's `liveWhen.argument` in the call about to be made (`ToolId::tierFor`):
    // "values" for `transaction.begin` makes the gate the values gesture's, which a show allows.
    [[nodiscard]] Gate gate(const ToolId& tool, std::string_view liveArgument = {}) const;
    [[nodiscard]] Gate gate(std::span<const ToolId> tools) const;
    // A tool named by string, for a tool this build may not have (programme 115's asset-root tools, such as
    // `project.localize_assets`): Hidden, "not in this build", until the registry has it. Prefer `gate(ToolId)` for a
    // tool in the generated header.
    [[nodiscard]] Gate gateByName(std::string_view name) const;
    // A call came back BUSY although the gate said Enabled: shown Busy until the next info tick, never re-queued.
    void noteBusy(const ToolId& tool, const ai::ToolError& error);

    [[nodiscard]] bool known() const { return built_ > 0; }
    [[nodiscard]] bool showActive() const { return showActive_; }
    [[nodiscard]] std::uint64_t builds() const { return built_; }

private:
    struct Key {
        bool show = false;
        std::string projectState;
        std::uint64_t project = 0;
        std::uint64_t scene = 0;
        std::uint64_t generation = 0;
        friend bool operator==(const Key&, const Key&) = default;
    };
    std::set<std::string, std::less<>> supported_;
    std::optional<Key> key_;
    std::map<std::string, std::string, std::less<>> unavailable_;
    std::map<std::string, std::string, std::less<>> denied_;
    std::map<std::string, BusyMark, std::less<>> busy_;
    bool showActive_ = false;
    std::uint64_t built_ = 0;
};

} // namespace avgen::ui::session
