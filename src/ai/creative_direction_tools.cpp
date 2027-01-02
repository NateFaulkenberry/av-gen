// The project's creative direction tools (ADR-3203). See creative_direction_tools.hpp.
//
// The rules about who may overwrite what are params::CreativeDirection's; this layer reads the arguments, applies the
// result through the project-block path (so undo, history and saving behave like every other block) and says plainly
// what was and was not changed.

#include "ai/creative_direction_tools.hpp"

#include "ai/tool_context.hpp"
#include "api/version.hpp"
#include "app/engine.hpp"
#include "params/creative_direction.hpp"

#include <fmt/format.h>

namespace avgen::ai {

namespace {

using nlohmann::json;
namespace schema = ai::schema;
using params::DirectionField;
using params::DirectionStatus;

constexpr const char* kBlock = "creativeDirection";

std::string fieldList() {
    std::string out;
    for (std::size_t i = 0; i < params::kDirectionFields; ++i) {
        out += (out.empty() ? "" : ", ") + std::string(params::directionKey(static_cast<DirectionField>(i)));
    }
    return out;
}

// Every field with its status, for the answer.
json directionJson(const params::CreativeDirection& d) {
    json out = json::object();
    for (std::size_t i = 0; i < params::kDirectionFields; ++i) {
        const auto field = static_cast<DirectionField>(i);
        out[std::string(params::directionKey(field))] = {{"status", std::string(params::directionStatusName(d.status(field)))},
                                                         {"text", d.entry(field).text}};
    }
    return out;
}

// Installs `next` through the block path. The change is one undo step (the session's transaction measures the block) and
// marks the project edited.
Result<void> install(ToolContext& ctx, const params::CreativeDirection& next, std::string how) {
    app::Engine& engine = ctx.engine();
    const json block = next.toJson();
    if (auto r = engine.checkProjectBlock(kBlock, block); !r) {
        return std::unexpected(r.error());
    }
    if (auto r = engine.applyProjectBlocks({{kBlock, block}}); !r) {
        return std::unexpected(r.error());
    }
    engine.bumpProjectRevision();
    ctx.changes().note("project/creativeDirection", std::move(how));
    return {};
}

ToolAnnotations editAnnotations() {
    ToolAnnotations a;
    a.mutatesProject = true;
    a.idempotent = true;
    a.undoable = true;
    a.requiresMainThread = true;
    // Like document.patch, which also writes the project document: held during a show (the edit costs a whole-document
    // snapshot).
    return withLive(std::move(a), LiveShow::Never, kLiveWhySnapshot);
}

ToolResult refuse(ToolErrorCode code, std::string message, std::string recovery, json details = nullptr) {
    return ToolResult::failure(code, std::move(message), std::move(recovery), std::move(details));
}

// ---- project.set_creative_direction ---------------------------------------------------------------------------------

ToolResult setDirection(const json& args, ToolContext& ctx) {
    app::Engine& engine = ctx.engine();
    std::vector<std::pair<DirectionField, std::string>> drafts;
    for (std::size_t i = 0; i < params::kDirectionFields; ++i) {
        const auto field = static_cast<DirectionField>(i);
        const std::string key(params::directionKey(field));
        if (const auto it = args.find(key); it != args.end() && it->is_string()) {
            drafts.emplace_back(field, it->get<std::string>());
        }
    }
    if (drafts.empty()) {
        return refuse(ToolErrorCode::InvalidArguments, "name at least one field to write",
                      "the fields are " + fieldList() + "; each takes a short text (at most 1000 characters)");
    }
    std::string asked = args.value("personAsked", std::string{});
    if (args.contains("personAsked") && asked.find_first_not_of(" \t\r\n") == std::string::npos) {
        return refuse(ToolErrorCode::InvalidArguments, "`personAsked` is empty", "quote what the person asked for, or leave it out",
                      json{{"field", "personAsked"}});
    }
    params::CreativeDirection next = engine.creativeDirection();
    const params::DirectionDraftOutcome outcome = next.applyDrafts(drafts, !asked.empty());

    json refused = json::array();
    bool theirs = false;
    for (const params::DirectionRefusal& r : outcome.refused) {
        refused.push_back({{"field", std::string(params::directionKey(r.field))}, {"reason", r.reason}});
        theirs = theirs || engine.creativeDirection().status(r.field) == DirectionStatus::Yours;
    }
    if (outcome.applied.empty()) {
        return refuse(theirs ? ToolErrorCode::PermissionDenied : ToolErrorCode::InvalidArguments,
                      "nothing was changed: " + outcome.refused.front().reason +
                          (outcome.refused.size() > 1 ? fmt::format(" (and {} more field(s) were refused)", outcome.refused.size() - 1)
                                                      : std::string{}),
                      theirs ? "a text the person wrote changes only when they ask for something that goes against it: then call again "
                               "with `personAsked`, their words. Otherwise leave it and say in your reply what you would change"
                             : "shorten the text and call again",
                      json{{"refused", refused}});
    }
    json replaced = json::array();
    for (const DirectionField f : outcome.replacedYours) {
        replaced.push_back(std::string(params::directionKey(f)));
    }
    const bool changed = !(next == engine.creativeDirection());
    if (changed) {
        if (auto r = install(ctx, next, replaced.empty() ? std::string("replace") : "replace, at the person's request: " + asked); !r) {
            return refuse(ToolErrorCode::InvalidArguments, r.error().message, "nothing was changed");
        }
    }
    json applied = json::array();
    for (const DirectionField f : outcome.applied) {
        applied.push_back(std::string(params::directionKey(f)));
    }
    json out{{"applied", applied}, {"refused", refused}, {"replacedYours", replaced}, {"changed", changed}, {"direction", directionJson(engine.creativeDirection())}};
    std::string summary = fmt::format("wrote {} field(s)", outcome.applied.size());
    if (!replaced.empty()) {
        summary += fmt::format("; {} of them the person's own text, at their request", replaced.size());
    }
    if (!outcome.refused.empty()) {
        summary += fmt::format("; {} not changed (the person's own text)", outcome.refused.size());
    }
    return ToolResult::ok(std::move(out), std::move(summary));
}

void add(ToolRegistry& r, std::string name, std::string title, std::string description, json input, json output, ToolFn fn) {
    Tool tool;
    tool.definition.name = std::move(name);
    tool.definition.title = std::move(title);
    tool.definition.description = std::move(description);
    tool.definition.inputSchema = std::move(input);
    tool.definition.outputSchema = std::move(output);
    tool.definition.annotations = editAnnotations();
    tool.definition.since = api::kApiLevel; // additive: a new tool is not a breaking change
    tool.execute = std::move(fn);
    r.add(std::move(tool));
}

} // namespace

nlohmann::json creativeDirectionContext(const app::Engine& engine) {
    const params::CreativeDirection& d = engine.creativeDirection();
    if (d.empty()) {
        return nullptr;
    }
    json out = json::object();
    for (std::size_t i = 0; i < params::kDirectionFields; ++i) {
        const auto field = static_cast<DirectionField>(i);
        if (d.status(field) == DirectionStatus::Empty) {
            continue;
        }
        out[std::string(params::directionKey(field))] =
            std::string(params::directionStatusName(d.status(field))) + ": " + d.entry(field).text;
    }
    return out;
}

void registerCreativeDirectionTools(ToolRegistry& registry) {
    json props = json::object();
    for (std::size_t i = 0; i < params::kDirectionFields; ++i) {
        const auto field = static_cast<DirectionField>(i);
        props[std::string(params::directionKey(field))] = schema::string(
            fmt::format("A short text for \"{}\" (at most {} characters). An empty text clears it.",
                        params::directionLabel(field), params::kDirectionLimit));
    }
    props["personAsked"] = schema::string("Only when the person asked for a change that goes against a text marked yours: their words. Without it such a text "
                                          "is refused.");
    const json answer = schema::object(
        {{"applied", schema::array(schema::string("field"), "The fields written")},
         {"refused", schema::array(json{{"type", "object"}}, "{field, reason} for each field not changed")},
         {"replacedYours", schema::array(schema::string("field"), "Those of them that held the person's own text")},
         {"changed", schema::boolean("false when every applied text was already what the field held")},
         {"direction", json{{"type", "object"}, {"description", "Every field: {status: yours|draft|empty, text}"}}}},
        {"applied", "refused", "replacedYours", "changed", "direction"}, true);

    add(registry, "project.set_creative_direction", "Write the creative direction",
        "Write the project's creative direction: world, mood (the mood and story), look, movement and avoid, each a few "
        "sentences at most (1000 characters). Keep it up to date from what the person says; what you write is a draft, and "
        "you may replace it later. A text marked yours is the person's own, from an older project: it is refused, by field, "
        "with the reason, unless they asked for a change that goes against it and you give their words in `personAsked`. "
        "The other fields you named are still written (the answer lists both). The creative direction is read from "
        "project.get_state.",
        schema::object(props), answer, setDirection);
}

} // namespace avgen::ai
