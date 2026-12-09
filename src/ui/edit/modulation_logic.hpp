#pragma once

// The Modulation tab's decisions, ImGui-free (ADR-2433; plan Phase E, E-6). The tab lists the project's routes
// (`modulation.list`), makes one with a chain (`modulation.create`), changes its depth as one gesture
// (`modulation.set_depth` inside a `GestureTransaction`) and removes it (`modulation.remove`, after a confirm the page
// draws itself). This file holds what is decided, not drawn:
//
//   - the rows `modulation.list` answers, and which of them a path or a typed fragment shows
//   - a route's chain read as stages, the values that differ from a fresh chain, in the order the engine runs them
//   - a route the person is making: a draft, checked by the engine's own chain reader before anything is sent
//   - the source picker's rows, grouped the way the bus names them
//   - the remove confirm: indices shift after a removal, so a confirm is tied to the route it was armed on
//
// A route's chain, op, polarity, component and source are edited in place (ADR-2434, `modulation.set_route`): the form
// starts from the route as a draft, and only what the person changed is sent. A route its owner remakes (a procedural
// graph, an entity's reactions) stays read-only. "Copy to a new route" remains for making a twin.

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace avgen::ui::edit {

inline constexpr double kDepthMin = -8.0; // modulation.set_depth / create's range
inline constexpr double kDepthMax = 8.0;
[[nodiscard]] double clampDepth(double amount);
[[nodiscard]] std::string depthText(double amount); // "+0.50", "-1.00"

// ---- the rows ------------------------------------------------------------------------------------------------------

struct RouteFinding {
    std::string rule;
    std::string verdict;
    std::string reason;
};

struct RouteRow {
    int index = 0;
    std::string source;
    std::string target;
    int component = -1;
    double amount = 0.0;
    std::string op = "add";
    std::string polarity = "unipolar";
    bool enabled = true;
    bool bound = true;
    double lastOutput = 0.0;
    std::string owner;   // "procedural graph" / "entity reaction": a route its owner remakes
    std::string verdict; // live / dead / hazard; empty when the answer carried no audit
    std::vector<RouteFinding> findings;
    nlohmann::json chain = nlohmann::json::object();

    // A route the person made can be removed; a graph's or an entity's would be recreated.
    [[nodiscard]] bool removable() const { return owner.empty(); }
    // What names the route across a re-read: indices shift, this does not (apart from a twin made on purpose).
    [[nodiscard]] std::string identity() const;
    [[nodiscard]] std::string title() const; // "audio.bass -> nodes/fog/density"
};

struct RouteList {
    std::vector<RouteRow> rows;
    std::size_t total = 0;
    double masterGain = 1.0;
};
// The `modulation.list` result. A malformed row is skipped, never a crash.
[[nodiscard]] RouteList parseRouteList(const nlohmann::json& result);

// The rows a path (exact target) and a typed fragment (source, target or owner, case-insensitive) leave. Empty filters
// leave every row. Returns indices into `rows`.
[[nodiscard]] std::vector<std::size_t> visibleRoutes(const std::vector<RouteRow>& rows, const std::string& targetPath,
                                                      const std::string& fragment);

// One line of what a route's liveness says, "" for a live route: "dead: <reason>".
[[nodiscard]] std::string verdictText(const RouteRow& row);

// ---- a route's chain, read-only --------------------------------------------------------------------------------------

struct ChainStage {
    std::string name;   // "Delay", "Gain", "Curve", ...
    std::string values; // "delayMs 120", "curve exp, curveAmount 2"
};
// The stages whose values differ from a fresh chain, in the order the engine runs them (the chain's own order:
// delay, gain, offset, curve, clamp, threshold, smoothing, envelope, remap, and the rest). Empty: a straight line.
[[nodiscard]] std::vector<ChainStage> chainStages(const nlohmann::json& chain);

// A fresh chain's value for one chain key (null for an unknown key): what the form shows before the person sets it.
[[nodiscard]] nlohmann::json chainDefault(const std::string& key);

// ---- a route being made --------------------------------------------------------------------------------------------

struct RouteDraft {
    std::string source;
    std::string target;
    double amount = 1.0;
    std::string op = "add";
    std::string polarity = "unipolar";
    int component = -1;
    // Only the keys the person set, in the project document's chain vocabulary.
    nlohmann::json chain = nlohmann::json::object();

    void setChain(const std::string& key, nlohmann::json value) { chain[key] = std::move(value); }
    void clearChain(const std::string& key) { chain.erase(key); }
};

// A copy of an existing route as a draft (the chain edit that has no tool: make the changed copy, remove the old one).
[[nodiscard]] RouteDraft draftFromRow(const RouteRow& row);

struct DraftCheck {
    bool ok = false;
    std::string problem; // the first thing wrong, in words; empty when ok
};
// Source and target named, the depth in range, op and polarity known, the chain readable by the engine's own reader
// (`params::chainFromJson`, so its limits are the engine's, not a copy of them here).
[[nodiscard]] DraftCheck checkDraft(const RouteDraft& draft);
// The `modulation.create` arguments. Only what differs from the tool's defaults beyond source and target is sent.
[[nodiscard]] nlohmann::json createArgs(const RouteDraft& draft);
// The history label of the creation: "Route audio.bass -> nodes/fog/density".
[[nodiscard]] std::string createLabel(const RouteDraft& draft);

// The `modulation.set_route` arguments for the draft `now` against the route as it was (`before`): the index, then only
// the fields that changed. The chain, when it changed, goes whole (the tool replaces it whole; `{}` is the default
// chain). The target and the depth are never sent. Empty `changed` means nothing to send.
struct RouteEdit {
    nlohmann::json args;
    bool changed = false;
};
[[nodiscard]] RouteEdit setRouteArgs(const RouteRow& before, const RouteDraft& now);
// The history label of an edit: "Edit route audio.bass -> nodes/fog/density".
[[nodiscard]] std::string editLabel(const RouteRow& before);

// The vocabularies the form offers (the engine's own names).
[[nodiscard]] const std::vector<std::string>& opNames();
[[nodiscard]] const std::vector<std::string>& polarityNames();
[[nodiscard]] const std::vector<std::string>& curveNames();
[[nodiscard]] const std::vector<std::string>& thresholdNames();
[[nodiscard]] const std::vector<std::string>& envelopeNames();

// ---- the source picker -----------------------------------------------------------------------------------------------

struct SignalRow {
    std::string name;
    std::string label;
    bool isEvent = false;
    double min = 0.0;
    double max = 1.0;
};
struct SignalGroup {
    std::string name; // the name up to its first dot: "audio", "stem", "midi"
    std::vector<SignalRow> rows;
};
// `signal.list`'s answer, in the bus's order, grouped by the first name segment (groups in first-seen order).
[[nodiscard]] std::vector<SignalGroup> groupSignals(const nlohmann::json& result);
[[nodiscard]] std::size_t signalCount(const std::vector<SignalGroup>& groups);

// ---- the remove confirm ----------------------------------------------------------------------------------------------

// Two clicks, built into the page. The first arms the route's row ("Remove? Yes / No"); only the second sends. Armed on
// a route's identity and index: when a re-read shows a different route at that index (another removal, an agent's
// edit), the confirm drops, so a click never removes a route the person was not looking at.
class RemoveConfirm {
public:
    void arm(const RouteRow& row) { armed_ = Armed{row.index, row.identity()}; }
    void cancel() { armed_.reset(); }
    [[nodiscard]] bool armedFor(const RouteRow& row) const {
        return armed_ && armed_->index == row.index && armed_->identity == row.identity();
    }
    [[nodiscard]] bool armed() const { return armed_.has_value(); }
    // The index to send, when still armed on this route; the confirm is spent either way.
    [[nodiscard]] std::optional<int> confirm(const RouteRow& row);
    // After a re-read: drops the confirm when its route is not where it was.
    void reconcile(const std::vector<RouteRow>& rows);

private:
    struct Armed {
        int index = 0;
        std::string identity;
    };
    std::optional<Armed> armed_;
};

} // namespace avgen::ui::edit
