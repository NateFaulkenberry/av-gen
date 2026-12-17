// ADR-2204: the view domain -- `view.get_state` and `view.set_mode`. Session-class tools over the host's
// `ViewHost` (api/view_host.hpp): they change what the viewport draws, never the project, its revisions or its dirty
// flag. A host with no viewport has no ViewHost, and the session reports both tools unavailable there.

#include "ai/tool_api.hpp"
#include "ai/tool_context.hpp"
#include "api/schema_types.hpp"
#include "api/session.hpp"
#include "api/version.hpp"
#include "api/view_host.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>

namespace avgen::api {

using nlohmann::json;
namespace schema = ai::schema;

const char* viewReasonName(ViewReason reason) {
    switch (reason) {
    case ViewReason::None: return "none";
    case ViewReason::Requested: return "requested";
    case ViewReason::OutputOpen: return "output open";
    case ViewReason::ShareOpen: return "share open";
    case ViewReason::PerformanceMode: return "performance mode";
    }
    return "none";
}

const char* viewClockName(ViewClock clock) {
    switch (clock) {
    case ViewClock::Frozen: return "frozen";
    case ViewClock::Ambient: return "ambient";
    case ViewClock::Running: return "running";
    }
    return "ambient";
}

namespace {

json supportedNames(const rendering::DraftDeclaration& d) {
    json out = json::array();
    for (const auto t : {rendering::DraftTreatment::Full, rendering::DraftTreatment::Reduced,
                         rendering::DraftTreatment::StandIn, rendering::DraftTreatment::Hidden}) {
        if (d.supports(t)) {
            out.push_back(rendering::draftTreatmentName(t));
        }
    }
    return out;
}

} // namespace

json ViewState::toJson() const {
    json rows = json::array();
    for (const auto& f : features) {
        rows.push_back(json{{"feature", f.feature},
                            {"label", f.label},
                            {"treatment", rendering::draftTreatmentName(f.treatment)},
                            {"standIn", f.standIn},
                            {"detail", f.detail}});
    }
    json decls = json::array();
    for (const auto& d : declared) {
        decls.push_back(json{{"feature", std::string(d.feature)},
                             {"label", std::string(d.label)},
                             {"defaultTreatment", rendering::draftTreatmentName(d.defaultTreatment)},
                             {"supported", supportedNames(d)}});
    }
    json presentJson = json::array();
    for (const std::string& id : present) {
        presentJson.push_back(id);
    }
    json hiddenJson = json::array();
    for (const std::string& id : hidden) {
        hiddenJson.push_back(id);
    }
    return json{{"mode", rendering::viewModeName(mode)},
                {"reason", reason == ViewReason::None ? json(nullptr) : json(viewReasonName(reason))},
                {"features", std::move(rows)},
                {"clock", viewClockName(clock)},
                {"available", json::array({"full", "draft"})},
                {"declared", std::move(decls)},
                {"present", std::move(presentJson)},
                {"hidden", std::move(hiddenJson)}};
}

ViewReason forcedViewReason(const ShowState& show) {
    for (const ShowReason r : show.reasons) {
        switch (r) {
        case ShowReason::Output: return ViewReason::OutputOpen;
        case ShowReason::Share: return ViewReason::ShareOpen;
        case ShowReason::Performance: return ViewReason::PerformanceMode;
        }
    }
    return ViewReason::None;
}

std::optional<ai::ToolError> viewModeRefusal(const ShowState& show, rendering::ViewMode requested, bool layersHidden) {
    if ((requested == rendering::ViewMode::Full && !layersHidden) || show.reasons.empty()) {
        return std::nullopt;
    }
    ai::ToolError e;
    e.code = ai::ToolErrorCode::FailedPrecondition;
    e.message = fmt::format("{} is refused while an audience is watching ({}): the output shows the final picture",
                            requested == rendering::ViewMode::Draft ? "Draft" : "Hiding a layer", show.reasonsText());
    e.recovery = "close the output or share, or leave performance mode, then ask again";
    e.details = json{{"field", "show"}, {"reasons", show.reasonsJson()}};
    return e;
}

std::optional<ai::ToolError> checkViewOverrides(
    const std::vector<rendering::DraftDeclaration>& declared,
    const std::vector<std::pair<std::string, rendering::DraftTreatment>>& features) {
    for (const auto& [id, t] : features) {
        const auto it = std::find_if(declared.begin(), declared.end(),
                                     [&](const rendering::DraftDeclaration& d) { return d.feature == id; });
        ai::ToolError e;
        e.code = ai::ToolErrorCode::InvalidArguments;
        e.details = json{{"field", "features." + id}};
        if (it == declared.end()) {
            e.message = fmt::format("no heavy feature has the id '{}'", id);
            e.recovery = "view.get_state lists the declared features";
            return e;
        }
        if (!it->supports(t)) {
            e.message = fmt::format("'{}' does not implement the treatment '{}'", id, rendering::draftTreatmentName(t));
            e.recovery = fmt::format("one of {}", supportedNames(*it).dump());
            return e;
        }
    }
    return std::nullopt;
}

std::optional<ai::ToolError> checkViewHidden(const std::vector<rendering::DraftDeclaration>& declared,
                                             const std::vector<std::string>& hidden) {
    for (const std::string& id : hidden) {
        const auto it = std::find_if(declared.begin(), declared.end(),
                                     [&](const rendering::DraftDeclaration& d) { return d.feature == id; });
        ai::ToolError e;
        e.code = ai::ToolErrorCode::InvalidArguments;
        e.details = json{{"field", "hidden"}};
        if (it == declared.end()) {
            e.message = fmt::format("no heavy feature has the id '{}'", id);
            e.recovery = "view.get_state lists the declared features";
            return e;
        }
        if (!it->supports(rendering::DraftTreatment::Hidden)) {
            e.message = fmt::format("'{}' cannot be hidden", id);
            e.recovery = "view.get_state's declared lists the treatments each feature implements";
            return e;
        }
    }
    return std::nullopt;
}

namespace {

ai::ToolAnnotations viewAnnotations(bool readOnly) {
    ai::ToolAnnotations a;
    a.readOnly = readOnly;
    a.mutatesSession = !readOnly;
    a.idempotent = true;
    a.undoable = false;
    a.requiresMainThread = true;
    a.requirements = {"viewport"};
    return ai::withLive(a, ai::LiveShow::Safe); // ADR-2411: the editor's view mode is not the show's picture
}

json stateSchema() {
    const std::vector<std::string> treatments{"full", "reduced", "standin", "hidden"};
    json row = schema::object({{"feature", schema::string("The feature's stable id, e.g. clouds")},
                               {"label", schema::string("Its badge label")},
                               {"treatment", schema::string("What Draft does to it now", treatments)},
                               {"standIn", schema::string("What the stand-in draws (when treatment is standin)")},
                               {"detail", schema::string("What Reduced keeps, e.g. 1 cascade, 1024")}},
                              {}, true);
    json decl = schema::object({{"feature", schema::string("The feature's stable id")},
                                {"label", schema::string("Its badge label")},
                                {"defaultTreatment", schema::string("What Draft does unless asked", treatments)},
                                {"supported", schema::array(schema::string("treatment", treatments),
                                                            "Every treatment it implements")}},
                               {}, true);
    return schema::object(
        {{"mode", schema::string("What the viewport draws", {"full", "draft"})},
         {"reason", typing::anyOf({json{{"type", "null"}},
                                   schema::string("Why", {"requested", "output open", "share open",
                                                          "performance mode"})},
                                  "Why the view is what it is: null in the default Full, requested, or the show reason "
                                  "that forced Full")},
         {"features", schema::array(row, "The treatments in force: only features the scene uses, only rows not at "
                                         "full; [] in Full. The badge reads this")},
         {"clock", schema::string("The parked clock", {"frozen", "ambient", "running"})},
         {"available", schema::array(schema::string("mode", {"full", "draft"}), "The modes view.set_mode accepts")},
         {"declared", schema::array(decl, "Every heavy feature's declaration, for an override menu")},
         {"present", schema::array(schema::string("feature", {}), "The declared features the open scene has: the Layers list")},
         {"hidden", schema::array(schema::string("feature", {}), "The layers turned off for looking, in either view")}},
        {}, true);
}

void add(ai::ToolRegistry& r, std::string name, std::string title, std::string description, json input,
         ai::ToolAnnotations annotations, json output, ai::ToolFn fn) {
    ai::Tool tool;
    tool.definition.name = std::move(name);
    tool.definition.title = std::move(title);
    tool.definition.description = std::move(description);
    tool.definition.inputSchema = std::move(input);
    tool.definition.outputSchema = std::move(output);
    tool.definition.annotations = std::move(annotations);
    tool.definition.since = kApiLevel; // new at this level; adding tools is not a breaking change
    tool.execute = std::move(fn);
    r.add(std::move(tool));
}

ai::ToolResult noSession(std::string_view tool) {
    return ai::ToolResult::failure(ai::ToolErrorCode::FailedPrecondition,
                                   fmt::format("'{}' runs inside a session, and this call has none", tool),
                                   "call it through api::Session::call");
}

ai::ToolResult noViewport(std::string_view tool) {
    return ai::ToolResult::failure(ai::ToolErrorCode::Unavailable,
                                   fmt::format("'{}' needs a viewport, and this host has none", tool),
                                   "use Studio, or render a Draft still with render.capture view: \"draft\"",
                                   json{{"field", "view"}});
}

ViewHost* viewHostOf(ai::ToolContext& ctx) {
    Session* session = ctx.session();
    return session == nullptr ? nullptr : session->host().view();
}

ai::ToolResult stateResult(const ViewState& s) {
    return ai::ToolResult::ok(s.toJson(), fmt::format("view {}{}; {} treatment(s) in force",
                                                      rendering::viewModeName(s.mode),
                                                      s.reason == ViewReason::None
                                                          ? std::string{}
                                                          : fmt::format(" ({})", viewReasonName(s.reason)),
                                                      s.features.size()));
}

} // namespace

void registerViewTools(ai::ToolRegistry& registry) {
    add(registry, "view.get_state", "View state",
        "What the host's viewport draws: Full (the final picture) or Draft (ADR-2200: heavy features reduced, drawn "
        "as a stand-in or hidden, so the editor stays responsive), why, and every treatment in force -- the badge "
        "reads `features` verbatim, so a feature never silently disappears. `declared` lists every heavy feature "
        "with the treatments it implements. Session state: it never touches the project.",
        schema::object({}), viewAnnotations(true), stateSchema(),
        [](const json&, ai::ToolContext& ctx) -> ai::ToolResult {
            if (ctx.session() == nullptr) {
                return noSession("view.get_state");
            }
            ViewHost* host = viewHostOf(ctx);
            if (host == nullptr) {
                return noViewport("view.get_state");
            }
            return stateResult(host->viewState());
        });

    add(registry, "view.set_mode", "Set the view",
        "Switch the host's viewport between Full and Draft (ADR-2200), with optional per-feature treatments for this "
        "session (`features`, e.g. {\"clouds\": \"standin\"}) and the parked clock while in Draft (`clock`: frozen, "
        "the default, or ambient). Applies on the next frame; compiles nothing. Draft is refused (FAILED_PRECONDITION, "
        "field show) while an output, a share or performance mode is open -- the audience sees the final picture; "
        "and opening one while in Draft forces Full. Full is always accepted. Never changes the project, its "
        "revisions or its dirty flag. Returns the state view.get_state reports.",
        schema::object({{"mode", schema::string("full or draft", {"full", "draft"})},
                        {"features", json{{"type", "object"},
                                          {"description", "Per-feature treatments for this session, by feature id "
                                                          "(view.get_state's declared): full, reduced, standin or "
                                                          "hidden"},
                                          {"additionalProperties", true}}}, // values checked by the tool
                        {"clock", schema::string("The parked clock while in Draft (default frozen)",
                                                 {"frozen", "ambient"})},
                        {"hidden", schema::array(schema::string("A feature id whose declaration implements hidden"),
                                                 "Layers to turn off for looking at the scene, in either view "
                                                 "(session state: never the project, never undoable). Refused while "
                                                 "an audience is watching, like Draft. Omit to show every layer")}},
                       {"mode"}),
        viewAnnotations(false), stateSchema(),
        [](const json& args, ai::ToolContext& ctx) -> ai::ToolResult {
            Session* session = ctx.session();
            if (session == nullptr) {
                return noSession("view.set_mode");
            }
            ViewHost* host = viewHostOf(ctx);
            if (host == nullptr) {
                return noViewport("view.set_mode");
            }
            ViewRequest request;
            request.mode = rendering::viewModeFromName(args.at("mode").get<std::string>()).value_or(
                rendering::ViewMode::Full);
            if (args.contains("features")) {
                for (const auto& [id, t] : args.at("features").items()) {
                    const auto treatment = rendering::draftTreatmentFromName(t.get<std::string>());
                    if (!treatment) {
                        return ai::ToolResult::failure(ai::ToolErrorCode::InvalidArguments,
                                                       fmt::format("'{}' is not a treatment", t.get<std::string>()),
                                                       "full, reduced, standin or hidden",
                                                       json{{"field", "features." + id}});
                    }
                    request.features.emplace_back(id, *treatment);
                }
            }
            if (args.contains("clock")) {
                request.clock = args.at("clock").get<std::string>() == "ambient" ? ViewClock::Ambient : ViewClock::Frozen;
            }
            if (args.contains("hidden")) {
                for (const json& id : args.at("hidden")) {
                    request.hidden.push_back(id.get<std::string>());
                }
            }
            if (auto refused = viewModeRefusal(session->host().showState(), request.mode, !request.hidden.empty())) {
                return ai::ToolResult::failure(std::move(*refused));
            }
            if (auto bad = checkViewOverrides(host->viewState().declared, request.features)) {
                return ai::ToolResult::failure(std::move(*bad));
            }
            if (auto bad = checkViewHidden(host->viewState().declared, request.hidden)) {
                return ai::ToolResult::failure(std::move(*bad));
            }
            if (auto refused = host->setViewMode(request)) {
                return ai::ToolResult::failure(std::move(*refused));
            }
            return stateResult(host->viewState());
        });
}

} // namespace avgen::api
