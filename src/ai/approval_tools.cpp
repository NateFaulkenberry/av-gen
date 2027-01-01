// The tools that write what the person has approved (ADR-3371). See approval_tools.hpp.

#include "ai/approval_tools.hpp"

#include "ai/tool_context.hpp"
#include "api/render_verdict.hpp"
#include "api/version.hpp"
#include "app/engine.hpp"
#include "params/approved_list.hpp"

#include <fmt/format.h>

#include <ctime>

namespace avgen::ai {

namespace {

using nlohmann::json;
namespace schema = ai::schema;
namespace fs = std::filesystem;

std::string utcNow() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

json listJson(const app::Engine& engine) {
    json list = engine.approved().toJson();
    return list.is_null() ? json::array() : list;
}

ToolResult approve(const json& args, ToolContext& ctx) {
    std::string picture;
    std::string note; // ADR-3448: they said it of a picture that does not show the scene in full
    if (const std::string given = args.value("picture", std::string{}); !given.empty()) {
        const auto file = ctx.paths().forRead(given);
        if (!file) {
            return ToolResult::failure(file.error());
        }
        std::error_code ec;
        const fs::path project = fs::weakly_canonical(ctx.paths().projectFolder(), ec);
        const fs::path relative = file->lexically_relative(project);
        if (project.empty() || relative.empty() || *relative.begin() == "..") {
            return ToolResult::failure(ToolErrorCode::PermissionDenied, fmt::format("'{}' is not in the project folder", given),
                                       "name a picture inside the project, e.g. one under renders/, or leave picture out",
                                       json{{"field", "picture"}});
        }
        picture = relative.generic_string();
        const json record = api::renderRecordOf(*file);
        if (const api::RenderVerdict verdict = api::renderVerdict(record); verdict.final == false) {
            note = api::verdictLine(verdict, api::fullRenderCall(record, *file));
        }
    }
    params::ApprovedList next = ctx.engine().approved();
    const auto made = next.approve(args.at("thing").get<std::string>(), args.at("words").get<std::string>(), std::move(picture), utcNow());
    if (!made) {
        return ToolResult::failure(ToolErrorCode::InvalidArguments, made.error().message, "nothing was recorded");
    }
    ctx.engine().setApproved(std::move(next));
    json one{{"id", made->id}, {"thing", made->thing}, {"words", made->words}, {"at", made->at}};
    if (!made->picture.empty()) {
        one["picture"] = made->picture;
    }
    json out{{"approved", std::move(one)}, {"count", ctx.engine().approved().items().size()}};
    std::string summary = fmt::format("approved: {}", made->thing);
    if (!note.empty()) {
        summary += "; the picture was a " + note;
        out["note"] = std::move(note);
    }
    return ToolResult::ok(std::move(out), std::move(summary));
}

ToolResult withdraw(const json& args, ToolContext& ctx) {
    const std::string id = args.at("id").get<std::string>();
    params::ApprovedList next = ctx.engine().approved();
    if (!next.withdraw(id)) {
        return ToolResult::failure(ToolErrorCode::NotFound, fmt::format("nothing approved has the id '{}'", id),
                                   "project.get_state lists what is approved, with ids", json{{"field", "id"}});
    }
    ctx.engine().setApproved(std::move(next));
    return ToolResult::ok(json{{"withdrawn", id}, {"approved", listJson(ctx.engine())}}, "no longer approved");
}

void add(ToolRegistry& r, std::string_view name, std::string title, std::string description, json input, json output, ToolFn fn) {
    Tool tool;
    tool.definition.name = std::string(name);
    tool.definition.title = std::move(title);
    tool.definition.description = std::move(description);
    tool.definition.inputSchema = std::move(input);
    tool.definition.outputSchema = std::move(output);
    ToolAnnotations a;
    // Not a project edit an undo or a rollback could take back: what the person said stays said (approval_tools.hpp).
    a.mutatesSession = true;
    a.idempotent = true;
    a.undoable = false;
    a.requiresMainThread = true;
    tool.definition.annotations = withLive(std::move(a), LiveShow::Never, "it changes the project the show is playing from");
    tool.definition.since = api::kApiLevel; // additive
    tool.execute = std::move(fn);
    r.add(std::move(tool));
}

} // namespace

nlohmann::json approvedContext(const app::Engine& engine) {
    if (engine.approved().empty()) {
        return nullptr;
    }
    json out = json::array();
    for (const params::ApprovedThing& a : engine.approved().items()) {
        out.push_back(json{{"id", a.id}, {"thing", a.thing}, {"at", a.at}});
    }
    return out;
}

void registerApprovalTools(ToolRegistry& registry) {
    add(registry, kApproveTool, "Record what the person approved",
        "Record one thing in the picture that the person has said is right, in their own words. Only when they have said so: "
        "never on your own judgement, and never because a review passed it. It keeps a reviewer or an agent from reopening "
        "the thing on its own; it locks nothing, and the person's newest request always wins. The same thing again renews "
        "its entry. Undoing a request does not take an approval back; project.withdraw_approval does. The list is in "
        "project.get_state (`approved`) and in Studio's Overview, where the person can remove an entry.",
        schema::object({{"thing", schema::string("What is approved, named so that anyone finds it in the picture: \"the glass dome "
                                                 "beside the water\" (at most 200 characters)")},
                        {"words", schema::string("What the person said, in their own words (at most 1000 characters)")},
                        {"picture", schema::string("The picture they said it about: a file in the project")}},
                       {"thing", "words"}),
        schema::object({{"approved", json{{"type", "object"}, {"description", "The entry: {id, thing, words, picture?, at}"}}},
                        {"note", schema::string("Only when the picture is a Preview: what it lacks, and the call that renders it in full")},
                        {"count", schema::integer("How many things are approved now")}},
                       {"approved", "count"}, true),
        approve);
    add(registry, kWithdrawApprovalTool, "Take an approval away",
        "Remove one entry from what the person has approved: when they ask for that thing to be changed (their request "
        "replaces the approval), or say they no longer like it. The thing is then judged like any other.",
        schema::object({{"id", schema::string("The entry's id, from project.get_state's `approved`")}}, {"id"}),
        schema::object({{"withdrawn", schema::string("The id")},
                        {"approved", schema::array(json{{"type", "object"}}, "What is still approved")}},
                       {"withdrawn", "approved"}, true),
        withdraw);
}

} // namespace avgen::ai
