// reference.fetch_image (ADR-3102). See reference_tools.hpp and assets/web_fetch.hpp.
//
//   tool body (host thread): the session's `network` permission (checked before the body), the URL's shape, the name,
//                            the project's references/web/ folder through the path policy; then a CPU job
//   job (worker thread):     fetch under the session's policy, sniff the bytes, read the header's pixel size, decode
//                            once with the engine's own loader, reserve two names, write the image and its source note

#include "api/reference_tools.hpp"

#include "ai/tool_api.hpp"
#include "ai/tool_context.hpp"
#include "api/cpu_jobs.hpp"
#include "api/open_for_write.hpp"
#include "api/path_policy.hpp"
#include "api/session.hpp"
#include "api/version.hpp"
#include "assets/image.hpp"
#include "assets/web_fetch.hpp"
#include "core/hash.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <fcntl.h>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>

namespace avgen::api {

namespace fs = std::filesystem;
using nlohmann::json;
namespace schema = ai::schema;
using ai::ToolErrorCode;
using ai::ToolResult;

namespace {

bool allowedNameChar(unsigned char c) {
    return std::isalnum(c) != 0 || c == ' ' || c == '-' || c == '_' || c == '(' || c == ')' || c == '.';
}

std::string trim(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '.')) {
        s.pop_back();
    }
    std::size_t start = 0;
    while (start < s.size() && s[start] == ' ') {
        ++start;
    }
    return s.substr(start);
}

// "brick.png" -> "brick": the bytes decide the extension, so a known image extension the person typed is dropped.
std::string withoutImageExtension(const std::string& name) {
    const std::size_t dot = name.rfind('.');
    if (dot == std::string::npos || dot == 0) {
        return name;
    }
    std::string ext = name.substr(dot + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (const char* known : {"png", "jpg", "jpeg", "hdr", "webp", "tif", "tiff", "gif", "bmp", "exr", "svg"}) {
        if (ext == known) {
            return name.substr(0, dot);
        }
    }
    return name;
}

std::string isoNow() {
    const std::time_t c = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &c);
#else
    gmtime_r(&c, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

// O_CREAT | O_EXCL | O_NOFOLLOW: made here, or refused because something (a file, a link) is already at the name.
bool createExclusive(const fs::path& p) {
#ifdef _WIN32
    const int fd = ::_open(p.string().c_str(), _O_CREAT | _O_EXCL | _O_WRONLY, 0644);
    if (fd < 0) {
        return false;
    }
    ::_close(fd);
#else
    const int fd = ::open(p.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) {
        return false;
    }
    ::close(fd);
#endif
    return true;
}

ai::ToolError jobError(ToolErrorCode code, std::string message, std::string recovery = {}) {
    return ai::ToolError{code, std::move(message), std::move(recovery), nullptr};
}

// A web fetch's refusal, as the tool's error.
ai::ToolError fetchError(const assets::WebFetchError& e) {
    if (e.kind == "cancelled") {
        return jobError(ToolErrorCode::Cancelled, "the fetch was cancelled", "call reference.fetch_image again");
    }
    if (e.kind == "address" || e.kind == "scheme" || e.kind == "credentials" || e.kind == "redirect") {
        return jobError(ToolErrorCode::PermissionDenied, e.message,
                        "fetch the image from its public https address (the page's own image link)");
    }
    if (e.kind == "too-large") {
        return jobError(ToolErrorCode::InvalidArguments, e.message, "find a smaller version of the image");
    }
    if (e.kind == "unavailable") {
        return jobError(ToolErrorCode::Unavailable, e.message);
    }
    if (e.kind == "invalid-url") {
        return jobError(ToolErrorCode::InvalidArguments, e.message, "pass the image's full https URL");
    }
    return jobError(ToolErrorCode::Unavailable, e.message, "check the URL, or try another source for the image");
}

struct FetchRequest {
    std::string url;
    std::string base;
    std::string purpose;
    fs::path folder;    // <project>/references/web, checked for writing on the host thread
    fs::path project;   // the project folder, for relative paths in the answer
    assets::WebFetchPolicy policy;
};

CpuJobOutcome runFetch(const FetchRequest& request, CpuJobContext& job) {
    CpuJobOutcome out;
    job.progress(0.05, "fetching");
    assets::WebFetchResult fetched;
    if (auto e = assets::fetchWeb(request.url, request.policy, [&job] { return job.cancelled(); }, fetched)) {
        out.error = fetchError(*e);
        return out;
    }
    job.progress(0.6, "checking the image");
    const std::span<const std::uint8_t> bytes(fetched.body);
    const std::string container = assets::sniffImageContainer(bytes);
    if (container == "svg") {
        out.error = jobError(ToolErrorCode::Unsupported,
                             "the file is an SVG: markup that can carry scripts and links, not pixels, so it is never saved",
                             "find a PNG or JPEG of the image");
        return out;
    }
    if (container != "png" && container != "jpeg" && container != "hdr") {
        out.error = jobError(ToolErrorCode::Unsupported,
                             fmt::format("the file is {}, not an image AV Gen reads (PNG, JPEG or Radiance HDR); it was "
                                         "not saved",
                                         container.empty() ? std::string("not an image") : "a " + container + " file"),
                             "find a PNG or JPEG of the image (the page's download or full-size link)");
        return out;
    }
    const auto header = assets::imageSizeFromMemory(bytes);
    if (!header) {
        out.error = jobError(ToolErrorCode::Unsupported, fmt::format("the image does not read: {}", header.error().message),
                             "try another source for the image");
        return out;
    }
    const std::uint64_t pixels = std::uint64_t(header->width) * header->height;
    const std::uint64_t maxPixels = header->hdr ? kReferenceMaxHdrPixels : kReferenceMaxPixels;
    if (header->width > kReferenceMaxSide || header->height > kReferenceMaxSide || pixels > maxPixels) {
        out.error = jobError(ToolErrorCode::InvalidArguments,
                             fmt::format("the image is {} x {} pixels, more than AV Gen decodes ({} a side, {} million "
                                         "pixels in all); it was not saved",
                                         header->width, header->height, kReferenceMaxSide, maxPixels / 1'000'000),
                             "find a smaller version of the image");
        return out;
    }
    if (job.cancelled()) {
        out.error = jobError(ToolErrorCode::Cancelled, "the fetch was cancelled", "call reference.fetch_image again");
        return out;
    }
    if (const auto decoded = assets::loadImageFromMemory(bytes, true, request.base); !decoded) {
        out.error = jobError(ToolErrorCode::Unsupported, fmt::format("the image does not decode: {}", decoded.error().message),
                             "try another source for the image");
        return out;
    }
    job.progress(0.85, "saving");
    std::error_code ec;
    fs::create_directories(request.folder, ec);
    const std::string extension = container == "jpeg" ? "jpg" : container;
    const auto names = reserveReferenceNames(request.folder, request.base, extension);
    if (!names) {
        out.error = jobError(ToolErrorCode::Unavailable, names.error());
        return out;
    }
    const std::string sha = sha256Hex(bytes);
    const std::string_view data(reinterpret_cast<const char*>(fetched.body.data()), fetched.body.size());
    const json source{{"url", request.url},
                      {"finalUrl", fetched.finalUrl},
                      {"redirects", fetched.redirects},
                      {"fetchedAt", isoNow()},
                      {"contentType", fetched.contentType},
                      {"bytes", fetched.body.size()},
                      {"sha256", sha},
                      {"container", container},
                      {"width", header->width},
                      {"height", header->height},
                      {"purpose", request.purpose}};
    const std::string sourceText = source.dump(2) + "\n";
    if (auto r = writeFileAtomic(names->image, data); !r) {
        fs::remove(names->image, ec);
        fs::remove(names->source, ec);
        out.error = jobError(ToolErrorCode::Unavailable, fmt::format("cannot write the image: {}", r.error().message));
        return out;
    }
    if (auto r = writeFileAtomic(names->source, sourceText); !r) {
        fs::remove(names->image, ec);
        fs::remove(names->source, ec);
        out.error = jobError(ToolErrorCode::Unavailable, fmt::format("cannot write the source note: {}", r.error().message));
        return out;
    }
    const auto relative = [&](const fs::path& p) { return p.lexically_relative(request.project).generic_string(); };
    out.result = json{{"path", names->image.string()},
                      {"relativePath", relative(names->image)},
                      {"source", names->source.string()},
                      {"bytes", fetched.body.size()},
                      {"width", header->width},
                      {"height", header->height},
                      {"container", container},
                      {"sha256", sha},
                      {"url", request.url},
                      {"finalUrl", fetched.finalUrl},
                      {"summary", fmt::format("saved {} ({} x {}, {} bytes)", relative(names->image), header->width,
                                              header->height, fetched.body.size())}};
    out.outputs.push_back(json{{"path", names->image.string()}, {"bytes", fetched.body.size()}, {"sha256", sha}});
    out.outputs.push_back(json{{"path", names->source.string()}, {"bytes", sourceText.size()}, {"sha256", sha256Hex(sourceText)}});
    return out;
}

ToolResult startFetch(const json& args, ai::ToolContext& ctx) {
    Session* session = ctx.session();
    if (session == nullptr) {
        return ToolResult::failure(ToolErrorCode::FailedPrecondition, "'reference.fetch_image' runs inside a session",
                                   "call it through api::Session::call");
    }
    FetchRequest request;
    request.url = args.at("url").get<std::string>();
    request.policy = session->webFetchPolicy();
    if (const auto bad = assets::checkWebUrl(request.url, request.policy)) {
        const ai::ToolError e = fetchError(*bad);
        return ToolResult::failure(e.code, e.message, e.recovery, json{{"field", "url"}});
    }
    const auto base = referenceBaseName(args.contains("name") ? std::optional<std::string>(args.at("name").get<std::string>())
                                                              : std::nullopt,
                                        request.url);
    if (!base) {
        return ToolResult::failure(ToolErrorCode::InvalidArguments, base.error(),
                                   "pass a plain name such as \"brick wall\", or leave name out", json{{"field", "name"}});
    }
    request.base = *base;
    request.purpose = args.value("purpose", std::string{});
    request.project = ctx.paths().projectFolder();
    if (request.project.empty()) {
        return ToolResult::failure(ToolErrorCode::FailedPrecondition,
                                   "there is no project folder to save the image in (the project has never been saved)",
                                   "save the project first (project.save_as), then fetch the image");
    }
    const auto folder = ctx.paths().forWrite((request.project / "references" / "web").string());
    if (!folder) {
        return ToolResult::failure(folder.error());
    }
    request.folder = *folder;
    json jobRequest{{"url", request.url}, {"name", request.base}};
    return startCpuJob(*session, "reference.fetch_image", "fetch", std::move(jobRequest),
                       [request](CpuJobContext& job) { return runFetch(request, job); });
}

} // namespace

std::expected<std::string, std::string> referenceBaseName(const std::optional<std::string>& given, const std::string& url) {
    if (given) {
        const std::string& name = *given;
        if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos ||
            name.find('\0') != std::string::npos) {
            return std::unexpected(fmt::format("'{}' is not a plain name: no folders, the image goes in references/web/",
                                               name));
        }
        if (name.starts_with('.')) {
            return std::unexpected(fmt::format("'{}' starts with a dot: a hidden or relative name is not used", name));
        }
        if (name.size() > 80) {
            return std::unexpected("the name is longer than 80 characters");
        }
        for (const char c : name) {
            if (!allowedNameChar(static_cast<unsigned char>(c))) {
                return std::unexpected(fmt::format("'{}' has a character a file name here does not take ('{}'): use "
                                                   "letters, digits, spaces and - _ ( ) .",
                                                   name, c));
            }
        }
        std::string base = trim(withoutImageExtension(name));
        if (base.empty() || std::all_of(base.begin(), base.end(), [](char c) { return c == '.'; })) {
            return std::unexpected(fmt::format("'{}' leaves no name", name));
        }
        return base;
    }
    // From the URL: the last part of its path, without query or fragment, cleaned.
    std::string path = url;
    if (const std::size_t scheme = path.find("://"); scheme != std::string::npos) {
        path = path.substr(scheme + 3);
    }
    path = path.substr(0, path.find_first_of("?#"));
    const std::size_t slash = path.find('/');
    std::string last = slash == std::string::npos ? std::string() : path.substr(path.rfind('/') + 1);
    std::string cleaned;
    for (const char c : last) {
        cleaned += allowedNameChar(static_cast<unsigned char>(c)) ? c : '-';
    }
    cleaned = trim(withoutImageExtension(cleaned));
    while (!cleaned.empty() && cleaned.front() == '.') {
        cleaned.erase(cleaned.begin());
    }
    if (cleaned.size() > 80) {
        cleaned.resize(80);
    }
    cleaned = trim(cleaned);
    if (cleaned.empty() || std::all_of(cleaned.begin(), cleaned.end(), [](char c) { return c == '-' || c == '.'; })) {
        return std::string("image");
    }
    return cleaned;
}

std::expected<ReservedNames, std::string> reserveReferenceNames(const fs::path& folder, const std::string& base,
                                                                const std::string& extension) {
    for (int n = 1; n < 1000; ++n) {
        const std::string stem = n == 1 ? base : fmt::format("{}-{}", base, n);
        ReservedNames names{folder / (stem + "." + extension), folder / (stem + ".source.json")};
        std::error_code ec;
        if (fs::exists(fs::symlink_status(names.image, ec)) || fs::exists(fs::symlink_status(names.source, ec))) {
            continue;
        }
        if (!createExclusive(names.image)) {
            continue;
        }
        if (!createExclusive(names.source)) {
            fs::remove(names.image, ec);
            continue;
        }
        return names;
    }
    return std::unexpected(fmt::format("no free name for '{}' in {}", base, folder.string()));
}

void registerReferenceTools(ai::ToolRegistry& registry) {
    ai::Tool tool;
    tool.definition.name = "reference.fetch_image";
    tool.definition.title = "Fetch a reference image from the web";
    tool.definition.description =
        "Download one image from the web into the open project's references/web/ folder, for reference: a photo of a "
        "material, a surface or a look to work from (and, later, to sample from). Find the image with web search and "
        "web fetch first, then pass its own https URL (the image file's, not the page's). Saved as "
        "references/web/<name>.<png|jpg|hdr> with <name>.source.json beside it, which keeps the URL it came from, the "
        "URL after redirects, when, the content type, the size, the sha256, the pixel size and `purpose`; say where "
        "the image came from when you use it. A CPU job: returns {job} at once; job.wait gives {path, relativePath, "
        "source, bytes, width, height, container, sha256, url, finalUrl}. Only https, only public addresses, at most "
        "5 redirects, at most 25 MB; PNG, JPEG or Radiance HDR (read from the bytes, never the name), at most 16384 "
        "pixels a side; an SVG, a web page or any other file is refused and nothing is saved. A name already taken "
        "gets -2, -3: nothing is overwritten. Needs a saved project (a folder to save into).";
    tool.definition.inputSchema = schema::object(
        {{"url", schema::string("The image's https URL")},
         {"name", schema::string("The file name without extension (one plain name: letters, digits, spaces, - _ ( ) .); "
                                 "default: from the URL")},
         {"purpose", schema::string("What it is for, kept in the source note: \"brick wall reference for the "
                                    "courtyard material\"")}},
        {"url"});
    tool.definition.outputSchema =
        schema::object({{"job", schema::string("The job's id: job.wait for the result, job.status for progress, "
                                               "job.cancel to stop")},
                        {"state", schema::string("queued")},
                        {"kind", schema::string("fetch")},
                        {"tool", schema::string("The tool that started it")}},
                       {"job", "state", "kind", "tool"}, true);
    ai::ToolAnnotations a;
    a.readOnly = false;
    a.mutatesProject = false; // a file beside the project, never its document
    a.mutatesSession = true;  // a job record
    a.idempotent = false;
    a.expensive = true;
    a.undoable = false;       // the files stay after an undo, as a render's do
    a.supportsCancellation = true;
    a.supportsProgress = true;
    a.deterministic = false;
    a.executionClass = ai::ExecutionClass::Job;
    a.permissions = {"write", "network"};
    tool.definition.annotations = ai::withLive(a, ai::LiveShow::Never,
                                               "fetching from the web competes with the live frame for the machine");
    tool.definition.since = kApiLevel; // additive
    tool.execute = startFetch;
    registry.add(std::move(tool));
}

} // namespace avgen::api
