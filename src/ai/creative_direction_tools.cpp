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
Result<void> install(ToolContext& ctx, const params::CreativeDirection& next) {
    app::Engine& engine = ctx.engine();
    const json block = next.toJson();
    if (auto r = engine.checkProjectBlock(kBlock, block); !r) {
        return std::unexpected(r.error());
    }
    if (auto r = engine.applyProjectBlocks({{kBlock, block}}); !r) {
        return std::unexpected(r.error());
    }
    engine.bumpProjectRevision();
    ctx.changes().note("project/creativeDirection", "replace");
    return {};
}

ToolAnnotations editAnnotations() {
    ToolAnnotations a;
    a.mutatesProject = true;
    a.idempotent = true;
    a.undoable = true;
    a.requiresMainThread = true;
    // Like document.patch, which also writes the project document: held during a show (the edit costs a whole-document
    // snapshot, and the person is not typing into a box while a show runs).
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
        return refuse(ToolErrorCode::InvalidArguments, "name at least one field to draft",
                      "the fields are " + fieldList() + "; each takes a short text (at most 1000 characters)");
    }
    params::CreativeDirection next = engine.creativeDirection();
    const params::DirectionDraftOutcome outcome = next.applyDrafts(drafts);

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
                      theirs ? "a field the person wrote is theirs to change; draft the other fields, or say in your reply what "
                               "you would change"
                             : "shorten the text and call again",
                      json{{"refused", refused}});
    }
    const bool changed = !(next == engine.creativeDirection());
    if (changed) {
        if (auto r = install(ctx, next); !r) {
            return refuse(ToolErrorCode::InvalidArguments, r.error().message, "nothing was changed");
        }
    }
    json applied = json::array();
    for (const DirectionField f : outcome.applied) {
        applied.push_back(std::string(params::directionKey(f)));
    }
    json out{{"applied", applied}, {"refused", refused}, {"changed", changed}, {"direction", directionJson(engine.creativeDirection())}};
    std::string summary = fmt::format("drafted {} field(s)", outcome.applied.size());
    if (!outcome.refused.empty()) {
        summary += fmt::format("; {} not changed (the person's own text)", outcome.refused.size());
    }
    return ToolResult::ok(std::move(out), std::move(summary));
}

// ---- project.write_creative_direction -------------------------------------------------------------------------------

ToolResult writeDirection(const json& args, ToolContext& ctx) {
    app::Engine& engine = ctx.engine();
    const auto field = params::directionFieldNamed(args.at("field").get<std::string>());
    if (!field) {
        return refuse(ToolErrorCode::InvalidArguments, "that is not a field", "the fields are " + fieldList(), json{{"field", "field"}});
    }
    const bool hasText = args.contains("text") && args.at("text").is_string();
    const bool keep = args.value("keep", false);
    if (hasText == keep) {
        return refuse(ToolErrorCode::InvalidArguments, "give either `text` (what was typed) or `keep: true`, not both and not neither",
                      "e.g. {field: \"world\", text: \"...\"} or {field: \"look\", keep: true}");
    }
    params::CreativeDirection next = engine.creativeDirection();
    if (keep) {
        if (!next.keep(*field)) {
            return refuse(ToolErrorCode::FailedPrecondition,
                          std::string(params::directionLabel(*field)) + " has no draft to keep",
                          "Keep applies to text an assistant drafted");
        }
    } else if (auto r = next.setByPerson(*field, args.at("text").get<std::string>()); !r) {
        return refuse(ToolErrorCode::InvalidArguments, r.error().message, "shorten the text", json{{"field", "text"}});
    }
    const bool changed = !(next == engine.creativeDirection());
    if (changed) {
        if (auto r = install(ctx, next); !r) {
            return refuse(ToolErrorCode::InvalidArguments, r.error().message, "nothing was changed");
        }
    }
    return ToolResult::ok(json{{"changed", changed}, {"direction", directionJson(engine.creativeDirection())}},
                          changed ? "creative direction changed" : "creative direction already was that");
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
            fmt::format("A short draft for \"{}\" (at most {} characters). An empty text clears your own draft.",
                        params::directionLabel(field), params::kDirectionLimit));
    }
    const json answer = schema::object(
        {{"applied", schema::array(schema::string("field"), "The fields written as drafts")},
         {"refused", schema::array(json{{"type", "object"}}, "{field, reason} for each field not changed")},
         {"changed", schema::boolean("false when every applied draft was already what the field held")},
         {"direction", json{{"type", "object"}, {"description", "Every field: {status: yours|draft|empty, text}"}}}},
        {"applied", "refused", "changed", "direction"}, true);

    add(registry, "project.set_creative_direction", "Draft the creative direction",
        "Draft text for the project's creative direction: world, mood (the mood and story), look, movement and avoid, "
        "each a few sentences at most (1000 characters). It fills a field that is empty or replaces your own earlier draft, "
        "and what you write is shown to the person as a draft they can keep, edit or ignore. A field holding the "
        "person's own text is never changed: it is refused, by field, with the reason, and the other fields you named "
        "are still drafted (the answer lists both). The creative direction is read from project.get_state.",
        schema::object(props), answer, setDirection);

    add(registry, std::string("project.write_creative_direction"), "Change the creative direction",
        "The person's own writing of the creative direction: text they typed into a field, or Keep on a draft. Only "
        "Studio's own session may call it; an assistant drafts with project.set_creative_direction.",
        schema::object({{"field", schema::string("Which field", {"world", "mood", "look", "movement", "avoid"})},
                        {"text", schema::string("What the person typed (at most 1000 characters); empty clears the field")},
                        {"keep", schema::boolean("true keeps the field's draft as the person's own text")}},
                       {"field"}),
        schema::object({{"changed", schema::boolean("whether anything changed")},
                        {"direction", json{{"type", "object"}, {"description", "Every field: {status, text}"}}}},
                       {"changed", "direction"}, true),
        writeDirection);
}

} // namespace avgen::ai
