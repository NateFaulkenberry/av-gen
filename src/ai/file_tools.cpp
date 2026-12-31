#include "ai/file_tools.hpp"

#include "ai/tool_context.hpp"
#include "api/path_policy.hpp"
#include "api/version.hpp"
#include "take/take_audio.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <functional>

#include <fcntl.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <unistd.h>

namespace avgen::ai {
namespace fs = std::filesystem;
using nlohmann::json;

namespace {

constexpr auto kMoment = std::chrono::milliseconds{150};
constexpr std::size_t kLargestText = 4 * 1024 * 1024;
constexpr std::size_t kLongestLine = 400;

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

struct Entry {
    fs::path path;
    bool folder = false;
    std::uint64_t bytes = 0;
};

// Where an answer stopped, as the person's paths are: the last path looked at. A walk goes in the order of its paths' parts,
// so "after" one is a plain comparison.
struct Walk {
    const api::PathPolicy& policy;
    fs::path after;
    std::chrono::steady_clock::time_point until = std::chrono::steady_clock::now() + kMoment;
    bool stopped = false;
    fs::path last{};

    // Every folder and plain file below `folder`, `visit` returning false to stop. Links are passed over.
    void run(const fs::path& folder, bool deep, const std::function<bool(const Entry&)>& visit) {
        std::error_code ec;
        std::vector<Entry> here;
        for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
            struct stat st {};
            if (::lstat(it->path().c_str(), &st) != 0 || (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode))) {
                continue;
            }
            here.push_back(Entry{it->path(), S_ISDIR(st.st_mode), static_cast<std::uint64_t>(st.st_size)});
        }
        std::sort(here.begin(), here.end(), [](const Entry& a, const Entry& b) { return a.path < b.path; });
        for (const Entry& e : here) {
            if (stopped) {
                return;
            }
            // Before the place to go on from, unless that place is inside this folder.
            const bool seen = !after.empty() && e.path <= after;
            const bool holds = e.folder && !after.empty() && pathWithin(after, e.path);
            if ((seen && !holds) || policy.closed(e.path)) {
                continue;
            }
            if (!seen) {
                if (std::chrono::steady_clock::now() > until && !last.empty()) {
                    stopped = true;
                    return;
                }
                if (!visit(e)) {
                    stopped = true;
                    return;
                }
                last = e.path;
            }
            if (e.folder && deep) {
                run(e.path, deep, visit);
            }
        }
    }
};

// A text file's bytes, or nothing: opened without following a link, and judged as the file that was opened.
std::optional<std::string> readText(const fs::path& path, const fs::path& root, const api::PathPolicy& policy) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return std::nullopt;
    }
    struct stat st {};
    bool good = ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 1 && static_cast<std::size_t>(st.st_size) <= kLargestText;
#ifdef __APPLE__
    char name[MAXPATHLEN] = {};
    good = good && ::fcntl(fd, F_GETPATH, name) == 0 && pathWithin(name, root) && !policy.closed(name);
#endif
    std::optional<std::string> out;
    if (good) {
        std::string text(static_cast<std::size_t>(st.st_size), '\0');
        std::size_t done = 0;
        while (done < text.size()) {
            const ssize_t n = ::read(fd, text.data() + done, text.size() - done);
            if (n <= 0) {
                break;
            }
            done += static_cast<std::size_t>(n);
        }
        text.resize(done);
        if (text.find('\0') == std::string::npos) {
            out = std::move(text);
        }
    }
    ::close(fd);
    return out;
}

std::expected<fs::path, ToolError> folderOf(const json& args, ToolContext& ctx) {
    const std::string given = args.value("folder", std::string{});
    if (given.empty() && ctx.paths().projectFolder().empty()) {
        return std::unexpected(ToolError{ToolErrorCode::InvalidArguments, "no project folder is open", "name a folder", {}});
    }
    const auto where = ctx.paths().forImport(given.empty() ? ctx.paths().projectFolder().string() : given);
    if (!where) {
        return std::unexpected(where.error());
    }
    std::error_code ec;
    const fs::path real = fs::canonical(*where, ec);
    if (ec || !fs::is_directory(real, ec)) {
        ToolError e;
        e.code = ToolErrorCode::InvalidArguments;
        e.message = fmt::format("'{}' is not a folder", given);
        e.recovery = "name a folder; read_file opens a file";
        return std::unexpected(std::move(e));
    }
    // The session also reads Downloads, so that a file there can be brought into the project. These tools send names and
    // lines of text to the model, so they look only in the open project and the folders the person listed.
    if (const api::PathPolicy& policy = ctx.paths(); policy.hasReadableFolders()) {
        const fs::path project = policy.projectFolder();
        bool open = !project.empty() && api::pathInside(real, project);
        for (const fs::path& listed : policy.readableFolders()) {
            open = open || api::pathInside(real, listed);
        }
        if (!open) {
            ToolError e;
            e.code = ToolErrorCode::PermissionDenied;
            e.message = fmt::format("'{}' is not a folder you may list or search", given);
            e.recovery = "the person can add it under Settings > Gemini > Readable folders; asset.list_importable and "
                         "asset.import still reach Downloads for files to bring into the project";
            return std::unexpected(std::move(e));
        }
    }
    return real;
}

std::string extensionOf(const json& args) {
    std::string e = lower(args.value("extension", std::string{}));
    return e.empty() || e.front() == '.' ? e : "." + e;
}

// `after`, when it is a place in the folder; anything else starts over.
fs::path startOf(const json& args, const fs::path& folder) {
    const fs::path after = args.value("after", std::string{});
    return after.is_absolute() && pathWithin(after, folder) ? after.lexically_normal() : fs::path{};
}

ToolResult list(const json& args, ToolContext& ctx) {
    const auto folder = folderOf(args, ctx);
    if (!folder) {
        return ToolResult::failure(folder.error());
    }
    const std::string contains = lower(args.value("contains", std::string{}));
    const std::string extension = extensionOf(args);
    const auto limit = static_cast<std::size_t>(args.value("limit", 200));
    json entries = json::array();
    Walk walk{ctx.paths(), startOf(args, *folder)};
    walk.run(*folder, args.value("recursive", false), [&](const Entry& e) {
        const std::string name = lower(e.path.filename().string());
        if ((!contains.empty() && name.find(contains) == std::string::npos) ||
            (!extension.empty() && (e.folder || lower(e.path.extension().string()) != extension))) {
            return true;
        }
        if (entries.size() == limit) {
            return false;
        }
        json one{{"path", e.path.string()}, {"kind", e.folder ? "folder" : "file"}};
        if (!e.folder) {
            one["bytes"] = e.bytes;
        }
        entries.push_back(std::move(one));
        return true;
    });
    json out{{"folder", folder->string()}, {"entries", std::move(entries)}};
    if (walk.stopped) {
        out["next"] = walk.last.string();
    }
    const std::size_t n = out["entries"].size();
    return ToolResult::ok(std::move(out), fmt::format("{} name{}", n, n == 1 ? "" : "s"));
}

ToolResult search(const json& args, ToolContext& ctx) {
    const auto folder = folderOf(args, ctx);
    if (!folder) {
        return ToolResult::failure(folder.error());
    }
    const std::string wanted = lower(args.at("text").get<std::string>());
    if (wanted.empty()) {
        return ToolResult::failure(ToolErrorCode::InvalidArguments, "there are no words to look for", "pass `text`");
    }
    const std::string extension = extensionOf(args);
    const auto limit = static_cast<std::size_t>(args.value("limit", 100));
    json matches = json::array();
    Walk walk{ctx.paths(), startOf(args, *folder)};
    walk.run(*folder, true, [&](const Entry& e) {
        if (e.folder || (!extension.empty() && lower(e.path.extension().string()) != extension)) {
            return true;
        }
        if (matches.size() >= limit) {
            return false;
        }
        const auto text = readText(e.path, *folder, ctx.paths());
        if (!text) {
            return true;
        }
        // A file is told whole, so that `next` never goes back into one; but not more than `limit` lines of it.
        std::size_t line = 1;
        std::size_t told = 0;
        for (std::size_t at = 0; at < text->size() && told < limit; ++line) {
            const std::size_t end = std::min(text->find('\n', at), text->size());
            const std::string words = text->substr(at, end - at);
            if (lower(words).find(wanted) != std::string::npos) {
                matches.push_back(json{{"path", e.path.string()}, {"line", line}, {"text", words.substr(0, kLongestLine)}});
                ++told;
            }
            at = end + 1;
        }
        return true;
    });
    json out{{"folder", folder->string()}, {"matches", std::move(matches)}};
    if (walk.stopped) {
        out["next"] = walk.last.string();
    }
    const std::size_t n = out["matches"].size();
    return ToolResult::ok(std::move(out), fmt::format("{} line{}", n, n == 1 ? "" : "s"));
}

Tool make(std::string_view name, std::string title, std::string description, json input, json output, ToolFn fn) {
    Tool tool;
    tool.listed = false; // offered to Gemini's roles; Claude Code has its own
    tool.definition.name = std::string(name);
    tool.definition.title = std::move(title);
    tool.definition.description = std::move(description);
    tool.definition.inputSchema = std::move(input);
    tool.definition.outputSchema = std::move(output);
    ToolAnnotations a;
    a.readOnly = true;
    a.permissions = {"read"};
    a.idempotent = true;
    tool.definition.annotations = withLive(std::move(a), LiveShow::Never, "reading the disk competes with the show for the machine");
    tool.definition.since = api::kApiLevel;
    tool.execute = std::move(fn);
    return tool;
}

json commonInput(json more) {
    more["folder"] = schema::string("The folder: a full path, or one inside the project. Default: the project folder");
    more["extension"] = schema::string("Only files of this kind: \"json\"");
    more["after"] = schema::string("Go on from an earlier answer's `next`");
    return more;
}

} // namespace

bool isFileTool(std::string_view tool) { return tool == kFilesListTool || tool == kFilesSearchTool; }

std::vector<Tool> fileTools() {
    std::vector<Tool> out;
    out.push_back(make(
        kFilesListTool, "List a folder",
        "The names in a folder of the project, or in a folder the person listed under Readable folders: files with their size, "
        "and folders. Links, and places that stay closed, are left out. A long answer has `next`: call again with it as `after`.",
        schema::object(commonInput({{"contains", schema::string("Only names that hold these letters")},
                                    {"recursive", schema::boolean("Look in the folders inside it too (default false)")},
                                    {"limit", schema::integer("At most this many names (default 200)", 1, 1000)}})),
        schema::object({{"folder", schema::string("The folder looked in")},
                        {"entries", schema::array(json{{"type", "object"}}, "Each {path, kind: file or folder, bytes?}")},
                        {"next", schema::string("Where to go on; absent when this was all")}},
                       {"folder", "entries"}),
        list));
    out.push_back(make(
        kFilesSearchTool, "Search text files",
        "The lines that hold some words, in every text file below a folder of the project or a folder the person listed under "
        "Readable folders. Plain words, not a pattern; capitals do not matter. Files over 4 MB and files that are not text are "
        "passed over. A long search has `next`, even with nothing found yet: call again with it as `after`.",
        schema::object(commonInput({{"text", schema::string("The words to look for")},
                                    {"limit", schema::integer("Stop after about this many lines (default 100)", 1, 500)}}),
                       {"text"}),
        schema::object({{"folder", schema::string("The folder looked in")},
                        {"matches", schema::array(json{{"type", "object"}}, "Each {path, line, text}")},
                        {"next", schema::string("Where to go on; absent when this was all")}},
                       {"folder", "matches"}),
        search));
    return out;
}

} // namespace avgen::ai
