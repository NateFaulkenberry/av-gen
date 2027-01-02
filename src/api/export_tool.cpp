#include "api/export_tool.hpp"

#include "ai/tool_api.hpp"
#include "ai/tool_context.hpp"
#include "api/cpu_jobs.hpp"
#include "api/path_policy.hpp"
#include "api/session.hpp"
#include "api/version.hpp"
#include "app/engine.hpp"
#include "app/project_export.hpp"
#include "app/project_package.hpp"

#include <fmt/format.h>

namespace avgen::api {

namespace fs = std::filesystem;
namespace exporting = app::exporting;
namespace schema = ai::schema;
using ai::ToolErrorCode;
using ai::ToolResult;
using nlohmann::json;

namespace {

bool there(const fs::path& p) {
    std::error_code ec;
    return fs::symlink_status(p, ec).type() != fs::file_type::not_found;
}

// The path the call gave, as a package: "Name.avgen", or a folder and a name without the ending.
fs::path packageAt(const fs::path& path) {
    return app::package::isPackage(path) ? path : fs::path(path.string() + std::string(app::package::kExtension));
}

ToolResult startExport(const json& args, ai::ToolContext& ctx) {
    Session* session = ctx.session();
    if (session == nullptr) {
        return ToolResult::failure(ToolErrorCode::FailedPrecondition, "'project.export' runs inside a session",
                                   "call it through api::Session::call");
    }
    app::Engine& engine = ctx.engine();
    if (engine.projectPath().empty()) {
        return ToolResult::failure(ToolErrorCode::FailedPrecondition,
                                   "there is no project to export (this work has never been saved)", "save the project first");
    }
    const PathPolicy& paths = ctx.paths();
    std::error_code ec;
    const std::string given = args.value("path", std::string{});
    fs::path target;
    if (given.empty() && paths.permissions().openProjectFolder) {
        // A session that works in whichever project is open may write in that folder alone. This one place beside it is AV
        // Gen's choice: nothing the caller says is in it, and nothing there is ever replaced.
        if (paths.permissions().projectAccess != ProjectAccess::ReadWrite) {
            return ToolResult::failure(ToolErrorCode::PermissionDenied, "this session may not write");
        }
        const fs::path moved = engine.projectMovedTo();
        target = sharedCopyPlace(moved.empty() ? engine.projectPath() : moved / engine.projectPath().filename());
    } else {
        const auto may = paths.forWrite(given.empty() ? sharedCopyPlace(engine.projectPath()).string() : packageAt(given).string());
        if (!may) {
            ai::ToolError why = may.error();
            if (paths.permissions().openProjectFolder) {
                why.recovery = "leave out `path` for a copy beside the project; for another place the person uses File > Export for Sharing";
            }
            return ToolResult::failure(std::move(why));
        }
        target = *may;
    }
    if (there(target)) {
        const fs::path free = exporting::freePlace(target);
        return ToolResult::failure(ToolErrorCode::Conflict, fmt::format("'{}' is there already, and an export never replaces anything", target.string()),
                                   fmt::format("export to '{}', or ask the person", free.string()),
                                   json{{"path", target.string()}, {"free", free.string()}});
    }

    const exporting::Boxes boxes{args.value("includeSources", false), args.value("includeVideos", false), args.value("includeRecordings", false)};
    auto turn = exporting::Exporter::shared().take(target, session->client().name);
    if (!turn) {
        return ToolResult::failure(ToolErrorCode::Busy, turn.error().message, "wait until it has ended, then call again");
    }
    auto scratch = exporting::Scratch::make();
    if (!scratch) {
        return ToolResult::failure(ToolErrorCode::Unavailable, scratch.error().message);
    }
    auto order = exporting::prepare(engine, target, boxes, false, (*scratch)->folder());
    if (!order) {
        return ToolResult::failure(ToolErrorCode::InvalidArguments, order.error().message, "", json{{"path", target.string()}});
    }
    ToolResult started = startCpuJob(*session, "project.export", "export", args,
        [turn = std::move(*turn), scratch = std::move(*scratch), order = std::move(*order)](CpuJobContext& job) {
            CpuJobOutcome out;
            const auto made = turn->run(order, [&](double at, const std::string& what) { job.progress(at, what); }, [&] { return job.cancelled(); });
            if (!made) {
                const bool stopped = made.error().message == exporting::kStopped;
                out.error = ai::ToolError{stopped ? ToolErrorCode::Cancelled : ToolErrorCode::Unavailable, made.error().message, "", nullptr};
                return out;
            }
            out.result = json{{"path", made->item.string()}, {"name", app::package::shownName(made->item)}, {"bytes", made->bytes},
                              {"files", made->files},        {"leftOut", made->leftOut}};
            if (order.boxes.sources) {
                out.result["withoutSource"] = made->withoutSource;
            }
            return out;
        });
    if (started.success) {
        started.value["path"] = target.string();
    }
    return started;
}

} // namespace

fs::path sharedCopyPlace(const fs::path& project) { return exporting::freePlace(exporting::defaultPlace(project)); }

void registerExportTool(ai::ToolRegistry& registry) {
    ai::ToolAnnotations a;
    a.readOnly = false;
    a.mutatesProject = false;
    a.mutatesSession = true; // a job record
    a.idempotent = false;
    a.expensive = true;
    a.undoable = false;
    a.supportsCancellation = true;
    a.supportsProgress = true;
    a.deterministic = false;
    a.executionClass = ai::ExecutionClass::Job;
    a.permissions = {"write"};
    ai::Tool t;
    t.definition.name = "project.export";
    t.definition.title = "Export the project for sharing";
    t.definition.description =
        "Make a copy of the open project to give to someone: one item, Name.avgen, with the project, its scene and settings and every file they use, "
        "and the credits and licenses of those files. Only when the person asks for it, never as a last step of other work. It is the project as it is now, "
        "changes that are not saved included; the project itself is not saved or changed. Always left out: chats, pictures and films made on the way, notes and "
        "review pictures, earlier versions, reports, and files the project does not use. Three things can be added, and all are off: turn one on ONLY when the "
        "person asked for that thing, as a recording can hold a voice and a source file can hold the names of folders on this Mac. Without `path` the copy goes "
        "beside the project as \"<Name> (shared).avgen\". It never replaces anything: a taken place is refused with a free name. One export runs at a time, the "
        "person's or yours. A job: job.wait gives {path, bytes, files, leftOut}; job.cancel stops it and leaves nothing. Tell the person where the copy is and "
        "what was left out.";
    t.definition.inputSchema = schema::object(
        {{"path", schema::string("Where the copy goes, a full path ending in .avgen, when the person named a place this session may write to")},
         {"includeSources", schema::boolean("Add the Blender and Houdini files the used models were made in (default false: only when asked for)")},
         {"includeVideos", schema::boolean("Add the finished videos in renders/ (default false: only when asked for)")},
         {"includeRecordings", schema::boolean("Add the live recordings, which can hold a voice (default false: only when asked for)")}},
        {});
    t.definition.outputSchema =
        schema::object({{"job", schema::string("The job's id: job.wait for the result, job.status for progress, job.cancel to stop")},
                        {"state", schema::string("queued")},
                        {"kind", schema::string("export")},
                        {"tool", schema::string("The tool that started it")},
                        {"path", schema::string("Where the copy will be")}},
                       {"job", "state", "kind", "tool", "path"}, true);
    t.definition.annotations = ai::withLive(a, ai::LiveShow::Never, "copying a whole project competes with the live frame for the machine");
    t.definition.since = kApiLevel;
    t.execute = startExport;
    registry.add(std::move(t));
}

} // namespace avgen::api
