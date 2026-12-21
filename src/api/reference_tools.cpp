// reference.fetch_image and reference.fetch_file (ADR-3102 and its amendment). See reference_tools.hpp and
// assets/web_fetch.hpp.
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
#include "assets/archive_extract.hpp"
#include "assets/contact_sheet.hpp"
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
#include <cmath>
#include <ctime>
#include <fstream>
#include <map>
#include <sstream>
#include <tuple>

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

// "brick.png" -> "brick": the bytes decide the extension, so a known extension the person typed is dropped.
std::string withoutExtension(const std::string& name, std::initializer_list<const char*> knownExtensions) {
    const std::size_t dot = name.rfind('.');
    if (dot == std::string::npos || dot == 0) {
        return name;
    }
    std::string ext = name.substr(dot + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (const char* known : knownExtensions) {
        if (ext == known) {
            return name.substr(0, dot);
        }
    }
    return name;
}

constexpr std::initializer_list<const char*> kImageExtensions{"png", "jpg", "jpeg", "hdr", "webp", "tif",
                                                              "tiff", "gif", "bmp", "exr", "svg"};
constexpr std::initializer_list<const char*> kFileExtensions{"glb", "gltf", "fbx", "bvh", "zip"};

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
    if (e.kind == "address" || e.kind == "host" || e.kind == "scheme" || e.kind == "credentials" || e.kind == "redirect") {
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

// ---- reference.board ----------------------------------------------------------------------------------------------------

constexpr std::size_t kBoardMinImages = 2;
constexpr std::size_t kBoardMaxImages = 16;
constexpr std::uint32_t kBoardCell = 256;

struct BoardRequest {
    std::string base;
    std::string title;
    std::uint32_t columns = 0;
    std::vector<fs::path> images; // each inside <project>/references, checked on the host thread
    fs::path folder;              // <project>/references/boards
    fs::path project;
};

// The host of a URL ("https://upload.example.org/a/b.jpg" -> "upload.example.org"); "" when there is none.
std::string hostOfUrl(const std::string& url) {
    std::string rest = url;
    if (const std::size_t scheme = rest.find("://"); scheme != std::string::npos) {
        rest = rest.substr(scheme + 3);
    }
    rest = rest.substr(0, rest.find_first_of("/?#"));
    if (const std::size_t at = rest.rfind('@'); at != std::string::npos) {
        rest = rest.substr(at + 1);
    }
    if (const std::size_t colon = rest.rfind(':'); colon != std::string::npos && rest.find(']') == std::string::npos) {
        rest = rest.substr(0, colon); // the port is not part of where it came from
    }
    return rest;
}

CpuJobOutcome runBoard(const BoardRequest& request, CpuJobContext& job) {
    CpuJobOutcome out;
    job.progress(0.05, "reading the images");
    std::vector<scene::TextureData> images;
    json members = json::array();
    for (std::size_t i = 0; i < request.images.size(); ++i) {
        if (job.cancelled()) {
            out.error = jobError(ToolErrorCode::Cancelled, "the board was cancelled", "call reference.board again");
            return out;
        }
        const fs::path& file = request.images[i];
        std::error_code ec;
        if (!fs::is_regular_file(file, ec) || fs::file_size(file, ec) > 64ull * 1024 * 1024) {
            out.error = jobError(ToolErrorCode::NotFound, fmt::format("'{}' is not an image file in the project (or is over 64 MB)",
                                                                       file.filename().string()),
                                 "list the images with their relativePath from reference.fetch_image");
            return out;
        }
        auto img = assets::loadImage(file, true);
        if (!img) {
            out.error = jobError(ToolErrorCode::Unsupported,
                                 fmt::format("'{}' does not read as an image: {}", file.filename().string(), img.error().message),
                                 "use PNG, JPEG or Radiance HDR files");
            return out;
        }
        json member{{"path", file.lexically_relative(request.project).generic_string()}};
        fs::path note = file;
        note.replace_extension(".source.json");
        std::ifstream in(note);
        if (in) {
            const json src = json::parse(in, nullptr, false);
            if (src.is_object()) {
                const std::string url = src.value("finalUrl", src.value("url", std::string{}));
                if (!url.empty()) {
                    member["url"] = url;
                    member["host"] = hostOfUrl(url);
                }
            }
        }
        members.push_back(std::move(member));
        images.push_back(std::move(*img));
        job.progress(0.05 + 0.7 * static_cast<double>(i + 1) / static_cast<double>(request.images.size()), "reading the images");
    }
    std::vector<const scene::TextureData*> tiles;
    for (const scene::TextureData& t : images) {
        tiles.push_back(&t);
    }
    std::uint32_t columns = request.columns;
    if (columns == 0) {
        columns = static_cast<std::uint32_t>(std::ceil(std::sqrt(static_cast<double>(tiles.size()))));
    }
    const scene::TextureData sheet = assets::contactSheet(tiles, kBoardCell, columns);
    job.progress(0.9, "saving");
    std::error_code ec;
    fs::create_directories(request.folder, ec);
    const auto names = reserveReferenceNames(request.folder, request.base, "png");
    if (!names) {
        out.error = jobError(ToolErrorCode::Unavailable, names.error());
        return out;
    }
    const auto drop = [&] {
        fs::remove(names->image, ec);
        fs::remove(names->source, ec);
    };
    if (auto w = assets::writePng(names->image, sheet.width, sheet.height,
                                  std::span<const std::uint8_t>(sheet.data.data(), sheet.data.size()));
        !w) {
        drop();
        out.error = jobError(ToolErrorCode::Unavailable, fmt::format("cannot write the board: {}", w.error().message));
        return out;
    }
    const json note{{"board", true}, {"title", request.title}, {"fetchedAt", isoNow()}, {"members", members},
                    {"width", sheet.width}, {"height", sheet.height}};
    const std::string noteText = note.dump(2) + "\n";
    if (auto w = writeFileAtomic(names->source, noteText); !w) {
        drop();
        out.error = jobError(ToolErrorCode::Unavailable, fmt::format("cannot write the board's note: {}", w.error().message));
        return out;
    }
    std::error_code sizeEc;
    const std::uint64_t bytes = fs::file_size(names->image, sizeEc);
    const auto relative = [&](const fs::path& p) { return p.lexically_relative(request.project).generic_string(); };
    out.result = json{{"path", names->image.string()},
                      {"relativePath", relative(names->image)},
                      {"source", names->source.string()},
                      {"width", sheet.width},
                      {"height", sheet.height},
                      {"images", members.size()},
                      {"summary", fmt::format("made the board {} from {} images ({} x {})", relative(names->image),
                                              members.size(), sheet.width, sheet.height)}};
    out.outputs.push_back(json{{"path", names->image.string()}, {"bytes", bytes}});
    out.outputs.push_back(json{{"path", names->source.string()}, {"bytes", noteText.size()}, {"sha256", sha256Hex(noteText)}});
    return out;
}

ToolResult startBoard(const json& args, ai::ToolContext& ctx) {
    Session* session = ctx.session();
    if (session == nullptr) {
        return ToolResult::failure(ToolErrorCode::FailedPrecondition, "'reference.board' runs inside a session",
                                   "call it through api::Session::call");
    }
    BoardRequest request;
    request.project = ctx.paths().projectFolder();
    if (request.project.empty()) {
        return ToolResult::failure(ToolErrorCode::FailedPrecondition,
                                   "there is no project folder to save the board in (the project has never been saved)",
                                   "save the project first (project.save_as)");
    }
    const auto base = referenceBaseName(args.contains("name") ? std::optional<std::string>(args.at("name").get<std::string>())
                                                              : std::nullopt,
                                        "board");
    if (!base) {
        return ToolResult::failure(ToolErrorCode::InvalidArguments, base.error(),
                                   "pass a plain name such as \"brick moods\", or leave name out", json{{"field", "name"}});
    }
    request.base = *base == "image" ? std::string("board") : *base;
    request.title = args.value("title", std::string{});
    request.columns = static_cast<std::uint32_t>(std::clamp(args.value("columns", 0), 0, 8));
    const json& list = args.at("images");
    if (!list.is_array() || list.size() < kBoardMinImages || list.size() > kBoardMaxImages) {
        return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                   fmt::format("a board takes {} to {} images", kBoardMinImages, kBoardMaxImages),
                                   "list the images' relativePath values from reference.fetch_image", json{{"field", "images"}});
    }
    const fs::path references = request.project / "references";
    for (const json& item : list) {
        if (!item.is_string()) {
            return ToolResult::failure(ToolErrorCode::InvalidArguments, "images holds project paths, as strings", "",
                                       json{{"field", "images"}});
        }
        fs::path p(item.get<std::string>());
        if (p.is_relative()) {
            p = request.project / p;
        }
        const auto checked = ctx.paths().forRead(p.string());
        if (!checked) {
            return ToolResult::failure(checked.error());
        }
        std::error_code ec;
        const fs::path rel = fs::weakly_canonical(*checked, ec).lexically_relative(fs::weakly_canonical(references, ec));
        if (rel.empty() || *rel.begin() == "..") {
            return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                       fmt::format("'{}' is not inside the project's references/ folder", item.get<std::string>()),
                                       "a board is made of reference images (references/web/...)", json{{"field", "images"}});
        }
        request.images.push_back(*checked);
    }
    const auto folder = ctx.paths().forWrite((request.project / "references" / "boards").string());
    if (!folder) {
        return ToolResult::failure(folder.error());
    }
    request.folder = *folder;
    json jobRequest{{"name", request.base}, {"images", list}};
    return startCpuJob(*session, "reference.board", "board", std::move(jobRequest),
                       [request](CpuJobContext& job) { return runBoard(request, job); });
}

} // namespace

namespace {
std::expected<std::string, std::string> baseNameFor(const std::optional<std::string>& given, const std::string& url,
                                                     std::initializer_list<const char*> extensions, const char* fallback) {
    if (given) {
        const std::string& name = *given;
        if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos ||
            name.find('\0') != std::string::npos) {
            return std::unexpected(fmt::format("'{}' is not a plain name: no folders, the file goes in references/web/",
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
        std::string base = trim(withoutExtension(name, extensions));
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
    cleaned = trim(withoutExtension(cleaned, extensions));
    while (!cleaned.empty() && cleaned.front() == '.') {
        cleaned.erase(cleaned.begin());
    }
    if (cleaned.size() > 80) {
        cleaned.resize(80);
    }
    cleaned = trim(cleaned);
    if (cleaned.empty() || std::all_of(cleaned.begin(), cleaned.end(), [](char c) { return c == '-' || c == '.'; })) {
        return std::string(fallback);
    }
    return cleaned;
}
} // namespace

std::expected<std::string, std::string> referenceBaseName(const std::optional<std::string>& given, const std::string& url) {
    return baseNameFor(given, url, kImageExtensions, "image");
}

std::expected<std::string, std::string> referenceFileBaseName(const std::optional<std::string>& given,
                                                                const std::string& url) {
    return baseNameFor(given, url, kFileExtensions, "download");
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

// ---- reference.fetch_file (ADR-3102 amendment) ------------------------------------------------------------------------

namespace {

std::uint32_t le32(std::span<const std::uint8_t> b, std::size_t at) {
    return std::uint32_t(b[at]) | (std::uint32_t(b[at + 1]) << 8) | (std::uint32_t(b[at + 2]) << 16) |
           (std::uint32_t(b[at + 3]) << 24);
}

bool startsWith(std::span<const std::uint8_t> b, std::string_view prefix) {
    return b.size() >= prefix.size() && std::equal(prefix.begin(), prefix.end(), b.begin(),
                                                   [](char c, std::uint8_t u) { return static_cast<std::uint8_t>(c) == u; });
}

std::expected<std::string, std::string> glbFormat(std::span<const std::uint8_t> b) {
    if (b.size() < 20) {
        return std::unexpected("the file is a GLB header with nothing after it");
    }
    if (le32(b, 4) != 2) {
        return std::unexpected(fmt::format("the file is a glTF {} binary; only glTF 2.0 is read", le32(b, 4)));
    }
    if (le32(b, 8) != b.size()) {
        return std::unexpected("the GLB's declared length does not match its size (a cut-off or altered file)");
    }
    const std::uint32_t jsonLength = le32(b, 12);
    if (le32(b, 16) != 0x4E4F534Au || std::uint64_t(jsonLength) + 20 > b.size()) {
        return std::unexpected("the GLB's first chunk is not its JSON");
    }
    const json doc = json::parse(b.begin() + 20, b.begin() + 20 + jsonLength, nullptr, false);
    if (doc.is_discarded() || !doc.is_object()) {
        return std::unexpected("the GLB's JSON does not parse");
    }
    const json asset = doc.value("asset", json::object());
    if (!asset.is_object() || !asset.value("version", std::string()).starts_with("2")) {
        return std::unexpected("the GLB does not say it is glTF 2.0");
    }
    // Self-contained only: a buffer or image that points at another file would be missing here, and a path in it is
    // never followed.
    for (const char* list : {"buffers", "images"}) {
        for (const json& item : doc.value(list, json::array())) {
            if (item.is_object() && item.contains("uri") &&
                !(item.at("uri").is_string() && item.at("uri").get<std::string>().starts_with("data:"))) {
                return std::unexpected(fmt::format("the GLB's {} point at other files; only a self-contained GLB is kept",
                                                   list));
            }
        }
    }
    return std::string("glb");
}

std::expected<std::string, std::string> bvhFormat(std::span<const std::uint8_t> b) {
    std::size_t i = startsWith(b, "\xEF\xBB\xBF") ? 3 : 0;
    for (std::size_t k = i; k < b.size(); ++k) {
        const std::uint8_t c = b[k];
        if (!(c == '\t' || c == '\n' || c == '\r' || (c >= 0x20 && c < 0x7F))) {
            return std::unexpected("the file starts like a BVH but holds bytes a motion-capture text does not");
        }
    }
    while (i < b.size() && std::isspace(b[i]) != 0) {
        ++i;
    }
    const std::string_view text(reinterpret_cast<const char*>(b.data()) + i, b.size() - i);
    if (!text.starts_with("HIERARCHY") || text.find("ROOT") == std::string_view::npos ||
        text.find("MOTION") == std::string_view::npos || text.find("Frames:") == std::string_view::npos) {
        return std::unexpected("the file is not a whole BVH (HIERARCHY, ROOT, MOTION and Frames: are expected)");
    }
    return std::string("bvh");
}

} // namespace

std::expected<std::string, std::string> modelFileFormat(std::span<const std::uint8_t> bytes) {
    if (startsWith(bytes, "glTF")) {
        return glbFormat(bytes);
    }
    if (startsWith(bytes, std::string_view("Kaydara FBX Binary  \0\x1a\0", 23))) {
        if (bytes.size() < 27) {
            return std::unexpected("the file is an FBX header with nothing after it");
        }
        const std::uint32_t version = le32(bytes, 23);
        if (version < 7100 || version > 9999) {
            return std::unexpected(fmt::format("the file is an FBX of version {}; Blender imports 7.1 (7100) and later",
                                               version));
        }
        return std::string("fbx");
    }
    if (startsWith(bytes, "; FBX") || startsWith(bytes, "\xEF\xBB\xBF; FBX")) {
        return std::unexpected("the file is an ASCII FBX, which Blender does not import; find the binary FBX");
    }
    if (startsWith(bytes, std::string_view("PK\x03\x04", 4))) {
        return std::string("zip");
    }
    {
        std::size_t i = startsWith(bytes, "\xEF\xBB\xBF") ? 3 : 0;
        while (i < bytes.size() && std::isspace(bytes[i]) != 0) {
            ++i;
        }
        if (startsWith(bytes.subspan(i), "HIERARCHY")) {
            return bvhFormat(bytes);
        }
    }
    if (const std::string kind = assets::sniffImageContainer(bytes); !kind.empty()) {
        if (kind == "html" || kind == "xml") {
            return std::unexpected("the file is a web page, not the model or animation file itself");
        }
        if (kind == "pdf") {
            return std::unexpected("the file is a PDF, not a model or animation");
        }
        return std::unexpected(fmt::format("the file is an image ({}), not a model or animation (reference.fetch_image "
                                           "keeps images)",
                                           kind));
    }
    if (startsWith(bytes, "{")) {
        return std::unexpected("the file is a .gltf (JSON whose data sits in other files); find the .glb");
    }
    if (startsWith(bytes, std::string_view("PK\x05\x06", 4))) {
        return std::unexpected("the file is an empty .zip");
    }
    return std::unexpected("the file is not a GLB, a binary FBX, a BVH or a .zip of them");
}

namespace {

struct FileFetchRequest {
    std::string url;
    std::string base;
    std::string purpose;
    std::string pageUrl;
    std::string licence;
    std::string licenceUrl;
    std::string licenceText;
    bool licenceTextTruncated = false;
    fs::path folder;
    fs::path project;
    assets::WebFetchPolicy policy;
};

constexpr std::size_t kLicenceTextMax = 20000;

std::string lowerExtension(const fs::path& p) {
    std::string e = p.extension().string();
    std::transform(e.begin(), e.end(), e.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return e.empty() ? e : e.substr(1);
}

// <folder>/<base>/ (made by the unpacker, so only checked free here) and <base>.source.json beside it (reserved).
std::expected<ReservedNames, std::string> reserveReferenceFolder(const fs::path& folder, const std::string& base) {
    for (int n = 1; n < 1000; ++n) {
        const std::string stem = n == 1 ? base : fmt::format("{}-{}", base, n);
        ReservedNames names{folder / stem, folder / (stem + ".source.json")};
        std::error_code ec;
        if (fs::exists(fs::symlink_status(names.image, ec)) || fs::exists(fs::symlink_status(names.source, ec))) {
            continue;
        }
        if (!createExclusive(names.source)) {
            continue;
        }
        return names;
    }
    return std::unexpected(fmt::format("no free name for '{}' in {}", base, folder.string()));
}

// Keeps what a model or an animation needs from an unpacked .zip: the model and animation files whose bytes check out,
// their textures and any licence or read-me text. Everything else is removed and listed.
struct ZipKept {
    std::vector<std::string> files;
    json skipped = json::array();
    int models = 0;
};
ZipKept pruneUnpacked(const fs::path& dir, const assets::UnpackedArchive& unpacked) {
    ZipKept out;
    for (const assets::ArchiveSkip& s : unpacked.skipped) {
        out.skipped.push_back(json{{"name", s.name}, {"why", s.why}});
    }
    for (const fs::path& rel : unpacked.files) {
        const fs::path file = dir / rel;
        const std::string ext = lowerExtension(rel);
        std::error_code ec;
        if (ext == "glb" || ext == "fbx" || ext == "bvh") {
            const std::string bytes = [&] {
                std::ifstream in(file, std::ios::binary);
                std::stringstream ss;
                ss << in.rdbuf();
                return ss.str();
            }();
            const auto format = modelFileFormat(
                std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()));
            if (!format || *format != ext) {
                fs::remove(file, ec);
                out.skipped.push_back(json{{"name", rel.generic_string()},
                                           {"why", format ? fmt::format("its bytes are {}, not {}", *format, ext)
                                                          : format.error()}});
                continue;
            }
            ++out.models;
        } else if (!(ext == "png" || ext == "jpg" || ext == "jpeg" || ext == "txt" || ext == "md")) {
            fs::remove(file, ec);
            out.skipped.push_back(json{{"name", rel.generic_string()},
                                       {"why", "not a model, animation, texture or text file"}});
            continue;
        }
        out.files.push_back(rel.generic_string());
    }
    return out;
}

CpuJobOutcome runFileFetch(const FileFetchRequest& request, CpuJobContext& job) {
    CpuJobOutcome out;
    job.progress(0.05, "fetching");
    assets::WebFetchPolicy policy = request.policy;
    policy.maxBytes = policy.maxFileBytes;
    assets::WebFetchResult fetched;
    if (auto e = assets::fetchWeb(request.url, policy, [&job] { return job.cancelled(); }, fetched)) {
        ai::ToolError err = fetchError(*e);
        if (e->kind == "too-large") {
            err.recovery = "find a smaller file, or the single animation or model instead of a whole pack";
        } else if (err.code == ToolErrorCode::PermissionDenied) {
            err.recovery = "fetch the file from its public https address (the page's own download link)";
        }
        out.error = std::move(err);
        return out;
    }
    job.progress(0.6, "checking the file");
    const std::span<const std::uint8_t> bytes(fetched.body);
    const auto format = modelFileFormat(bytes);
    if (!format) {
        out.error = jobError(ToolErrorCode::Unsupported, format.error() + "; nothing was saved",
                             "find the GLB, binary FBX or BVH itself (the page's download link)");
        return out;
    }
    if (job.cancelled()) {
        out.error = jobError(ToolErrorCode::Cancelled, "the fetch was cancelled", "call reference.fetch_file again");
        return out;
    }
    job.progress(0.8, "saving");
    std::error_code ec;
    fs::create_directories(request.folder, ec);
    const std::string sha = sha256Hex(bytes);
    json source{{"url", request.url},
                {"finalUrl", fetched.finalUrl},
                {"redirects", fetched.redirects},
                {"pageUrl", request.pageUrl},
                {"licence", request.licence},
                {"licenceUrl", request.licenceUrl},
                {"licenceText", request.licenceText},
                {"fetchedAt", isoNow()},
                {"contentType", fetched.contentType},
                {"bytes", fetched.body.size()},
                {"sha256", sha},
                {"format", *format},
                {"purpose", request.purpose}};
    if (request.licenceTextTruncated) {
        source["licenceTextTruncated"] = true;
    }
    const auto relative = [&](const fs::path& p) { return p.lexically_relative(request.project).generic_string(); };
    json result{{"bytes", fetched.body.size()}, {"format", *format}, {"sha256", sha}, {"url", request.url},
                {"finalUrl", fetched.finalUrl}};
    const std::string_view data(reinterpret_cast<const char*>(fetched.body.data()), fetched.body.size());
    if (*format != "zip") {
        const auto names = reserveReferenceNames(request.folder, request.base, *format);
        if (!names) {
            out.error = jobError(ToolErrorCode::Unavailable, names.error());
            return out;
        }
        if (auto r = writeFileAtomic(names->image, data); !r) {
            fs::remove(names->image, ec);
            fs::remove(names->source, ec);
            out.error = jobError(ToolErrorCode::Unavailable, fmt::format("cannot write the file: {}", r.error().message));
            return out;
        }
        const std::string sourceText = source.dump(2) + "\n";
        if (auto r = writeFileAtomic(names->source, sourceText); !r) {
            fs::remove(names->image, ec);
            fs::remove(names->source, ec);
            out.error = jobError(ToolErrorCode::Unavailable, fmt::format("cannot write the source note: {}", r.error().message));
            return out;
        }
        result["path"] = names->image.string();
        result["relativePath"] = relative(names->image);
        result["source"] = names->source.string();
        result["summary"] = fmt::format("saved {} ({}, {} bytes)", relative(names->image), *format, fetched.body.size());
        out.outputs.push_back(json{{"path", names->image.string()}, {"bytes", fetched.body.size()}, {"sha256", sha}});
        out.outputs.push_back(json{{"path", names->source.string()}, {"bytes", sourceText.size()}, {"sha256", sha256Hex(sourceText)}});
        out.result = std::move(result);
        return out;
    }
    // A .zip: unpacked into references/web/<name>/ with the archive guard, then only what a model needs is kept.
    const auto names = reserveReferenceFolder(request.folder, request.base);
    if (!names) {
        out.error = jobError(ToolErrorCode::Unavailable, names.error());
        return out;
    }
    const fs::path temp = request.folder / fmt::format(".fetch-{}-{}.zip", sha.substr(0, 16), ::getpid());
    const auto cleanUp = [&] {
        fs::remove(temp, ec);
        fs::remove(names->source, ec);
    };
    if (auto r = writeFileAtomic(temp, data); !r) {
        cleanUp();
        out.error = jobError(ToolErrorCode::Unavailable, fmt::format("cannot write the archive: {}", r.error().message));
        return out;
    }
    assets::ArchiveLimits limits;
    limits.maxTotalBytes = kFetchZipMaxTotal;
    limits.maxFileBytes = kFetchZipMaxFile;
    limits.maxEntries = kFetchZipMaxEntries;
    limits.maxDepth = 16;
    auto unpacked = assets::unpackArchive(temp, names->image, limits);
    fs::remove(temp, ec);
    if (!unpacked) {
        cleanUp();
        out.error = jobError(ToolErrorCode::Unsupported, fmt::format("{}; nothing was saved", unpacked.error().message),
                             "find the single file, or another source for it");
        return out;
    }
    ZipKept kept = pruneUnpacked(names->image, *unpacked);
    if (kept.models == 0) {
        fs::remove_all(names->image, ec);
        cleanUp();
        out.error = jobError(ToolErrorCode::Unsupported,
                             "the .zip holds no GLB, binary FBX or BVH that checks out; nothing was saved",
                             "find the archive with the model or animation in it, or the file itself");
        return out;
    }
    source["files"] = kept.files;
    source["skipped"] = kept.skipped;
    const std::string sourceText = source.dump(2) + "\n";
    if (auto r = writeFileAtomic(names->source, sourceText); !r) {
        fs::remove_all(names->image, ec);
        cleanUp();
        out.error = jobError(ToolErrorCode::Unavailable, fmt::format("cannot write the source note: {}", r.error().message));
        return out;
    }
    result["path"] = names->image.string();
    result["relativePath"] = relative(names->image);
    result["source"] = names->source.string();
    result["files"] = kept.files;
    result["skipped"] = kept.skipped;
    result["summary"] = fmt::format("unpacked {} into {} ({} files kept, {} left out)", request.base,
                                    relative(names->image), kept.files.size(), kept.skipped.size());
    out.outputs.push_back(json{{"path", names->image.string()}, {"bytes", unpacked->bytes}});
    out.outputs.push_back(json{{"path", names->source.string()}, {"bytes", sourceText.size()}, {"sha256", sha256Hex(sourceText)}});
    out.result = std::move(result);
    return out;
}

std::expected<std::string, std::string> boundedText(const json& args, const char* key, std::size_t max, bool required) {
    if (!args.contains(key)) {
        if (required) {
            return std::unexpected(fmt::format("`{}` is required", key));
        }
        return std::string();
    }
    if (!args.at(key).is_string()) {
        return std::unexpected(fmt::format("`{}` is text", key));
    }
    std::string v = args.at(key).get<std::string>();
    if (v.find('\0') != std::string::npos) {
        return std::unexpected(fmt::format("`{}` holds a NUL character", key));
    }
    if (v.size() > max) {
        return std::unexpected(fmt::format("`{}` is longer than {} characters", key, max));
    }
    if (required && trim(v).empty()) {
        return std::unexpected(fmt::format("`{}` is empty", key));
    }
    return v;
}

ToolResult startFileFetch(const json& args, ai::ToolContext& ctx) {
    Session* session = ctx.session();
    if (session == nullptr) {
        return ToolResult::failure(ToolErrorCode::FailedPrecondition, "'reference.fetch_file' runs inside a session",
                                   "call it through api::Session::call");
    }
    FileFetchRequest request;
    request.url = args.at("url").get<std::string>();
    request.policy = session->webFetchPolicy();
    if (const auto bad = assets::checkWebUrl(request.url, request.policy)) {
        const ai::ToolError e = fetchError(*bad);
        return ToolResult::failure(e.code, e.message,
                                   e.code == ToolErrorCode::PermissionDenied
                                       ? "fetch the file from its public https address (the page's own download link)"
                                       : "pass the file's full https URL",
                                   json{{"field", "url"}});
    }
    const auto base = referenceFileBaseName(
        args.contains("name") ? std::optional<std::string>(args.at("name").get<std::string>()) : std::nullopt, request.url);
    if (!base) {
        return ToolResult::failure(ToolErrorCode::InvalidArguments, base.error(),
                                   "pass a plain name such as \"deer walk\", or leave name out", json{{"field", "name"}});
    }
    request.base = *base;
    const auto licence = boundedText(args, "licence", 200, true);
    if (!licence) {
        return ToolResult::failure(ToolErrorCode::InvalidArguments, licence.error(),
                                   "say the licence the page gives the file (\"CC0 1.0\", \"public domain\")",
                                   json{{"field", "licence"}});
    }
    request.licence = trim(*licence);
    for (const auto& [key, max, into] : {std::tuple{"pageUrl", std::size_t(2048), &request.pageUrl},
                                         std::tuple{"licenceUrl", std::size_t(2048), &request.licenceUrl},
                                         std::tuple{"purpose", std::size_t(2000), &request.purpose}}) {
        const auto v = boundedText(args, key, max, false);
        if (!v) {
            return ToolResult::failure(ToolErrorCode::InvalidArguments, v.error(), "", json{{"field", key}});
        }
        *into = *v;
    }
    if (args.contains("licenceText")) {
        if (!args.at("licenceText").is_string()) {
            return ToolResult::failure(ToolErrorCode::InvalidArguments, "`licenceText` is text", "",
                                       json{{"field", "licenceText"}});
        }
        request.licenceText = args.at("licenceText").get<std::string>();
        request.licenceText.erase(std::remove(request.licenceText.begin(), request.licenceText.end(), '\0'),
                                  request.licenceText.end());
        if (request.licenceText.size() > kLicenceTextMax) {
            request.licenceText.resize(kLicenceTextMax);
            request.licenceTextTruncated = true;
        }
    }
    request.project = ctx.paths().projectFolder();
    if (request.project.empty()) {
        return ToolResult::failure(ToolErrorCode::FailedPrecondition,
                                   "there is no project folder to save the file in (the project has never been saved)",
                                   "save the project first (project.save_as), then fetch the file");
    }
    const auto folder = ctx.paths().forWrite((request.project / "references" / "web").string());
    if (!folder) {
        return ToolResult::failure(folder.error());
    }
    request.folder = *folder;
    json jobRequest{{"url", request.url}, {"name", request.base}};
    return startCpuJob(*session, "reference.fetch_file", "fetch", std::move(jobRequest),
                       [request](CpuJobContext& job) { return runFileFetch(request, job); });
}

} // namespace

// ---- reference.fetch_texture_set --------------------------------------------------------------------------------------

namespace {

std::string lowered(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::vector<std::string> nameTokens(std::string_view fileName) {
    std::string stem(fileName);
    if (const std::size_t dot = stem.rfind('.'); dot != std::string::npos && dot > 0) {
        stem = stem.substr(0, dot);
    }
    std::vector<std::string> tokens;
    std::string cur;
    for (const char ch : stem) {
        if (std::isalnum(static_cast<unsigned char>(ch)) != 0) {
            cur += static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        } else if (!cur.empty()) {
            tokens.push_back(std::move(cur));
            cur.clear();
        }
    }
    if (!cur.empty()) {
        tokens.push_back(std::move(cur));
    }
    return tokens;
}

bool oneOf(const std::string& t, std::initializer_list<const char*> names) {
    return std::any_of(names.begin(), names.end(), [&](const char* n) { return t == n; });
}

constexpr std::initializer_list<const char*> kNormalWords{"nor", "normal", "nrm", "normalmap"};

} // namespace

TextureMapKind classifyTextureMap(std::string_view fileName) {
    const std::vector<std::string> tokens = nameTokens(fileName);
    // The suffix decides (the asset's own name may say "metal"): the last token that names a map wins.
    for (std::size_t i = tokens.size(); i-- > 0;) {
        const std::string& t = tokens[i];
        if (oneOf(t, {"gl", "opengl"}) && i > 0 && oneOf(tokens[i - 1], kNormalWords)) return {"normal", "opengl"};
        if (oneOf(t, {"dx", "directx"}) && i > 0 && oneOf(tokens[i - 1], kNormalWords)) return {"normal", "directx"};
        if (oneOf(t, {"normalgl", "normalopengl", "norgl"})) return {"normal", "opengl"};
        if (oneOf(t, {"normaldx", "normaldirectx", "nordx"})) return {"normal", "directx"};
        if (oneOf(t, kNormalWords)) return {"normal", "unknown"};
        if (i > 0 && t == "color" && oneOf(tokens[i - 1], {"base"})) return {"baseColor", ""};
        if (i > 0 && t == "occlusion" && tokens[i - 1] == "ambient") return {"ao", ""};
        if (oneOf(t, {"color", "colour", "albedo", "diffuse", "diff", "basecolor", "col"})) return {"baseColor", ""};
        if (oneOf(t, {"roughness", "rough", "rgh"})) return {"roughness", ""};
        if (oneOf(t, {"ao", "ambientocclusion", "occlusion", "occ"})) return {"ao", ""};
        if (oneOf(t, {"metalness", "metallic", "metal", "mtl"})) return {"metalness", ""};
        if (oneOf(t, {"displacement", "disp", "height", "heightmap"})) return {"height", ""};
        if (oneOf(t, {"arm", "orm"})) return {"orm", ""};
        if (oneOf(t, {"opacity", "alpha"})) return {"opacity", ""};
        if (oneOf(t, {"emission", "emissive", "emit"})) return {"emissive", ""};
    }
    return {"other", ""};
}

namespace {

struct TextureSetRequest {
    std::vector<std::string> urls;
    std::string base;
    std::string purpose;
    std::string pageUrl;
    std::string licence;
    fs::path folder;  // <project>/references/textures
    fs::path project;
    assets::WebFetchPolicy policy;
};

std::string siteOf(const std::string& url) {
    const std::string host = lowered(hostOfUrl(url));
    if (host == "polyhaven.com" || host == "dl.polyhaven.org") return "Poly Haven";
    if (host == "ambientcg.com") return "ambientCG";
    return host;
}

// A file of a texture set is kept only when its name and its bytes both say PNG, JPEG or EXR (and a PNG or JPEG's header
// is a size the engine decodes).
std::string imageKeepProblem(const fs::path& file, std::string& kindOut) {
    const std::string ext = lowered(file.extension().string());
    if (ext != ".png" && ext != ".jpg" && ext != ".jpeg" && ext != ".exr") {
        return "not a PNG, JPEG or EXR image";
    }
    std::ifstream in(file, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string bytes = ss.str();
    const std::span<const std::uint8_t> view(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size());
    const std::string kind = assets::sniffImageContainer(view);
    const std::string want = ext == ".png" ? "png" : ext == ".exr" ? "exr" : "jpeg";
    if (kind != want) {
        return fmt::format("its bytes are {}, not {}", kind.empty() ? std::string("not an image") : kind, want);
    }
    if (kind != "exr") {
        const auto header = assets::imageSizeFromMemory(view);
        if (!header) {
            return "the image header does not read: " + header.error().message;
        }
        if (header->width > kReferenceMaxSide || header->height > kReferenceMaxSide ||
            std::uint64_t(header->width) * header->height > kReferenceMaxPixels) {
            return fmt::format("{} x {} pixels is more than AV Gen decodes", header->width, header->height);
        }
    }
    kindOut = kind;
    return {};
}

int extensionRank(const std::string& rel) {
    const std::string ext = lowered(fs::path(rel).extension().string());
    return ext == ".png" ? 0 : (ext == ".jpg" || ext == ".jpeg") ? 1 : 2;
}

json mapTextureSet(const std::string& setRel, const std::vector<std::string>& files) {
    struct Pick {
        std::string file;
        std::string convention;
        int rank = 99;
    };
    std::map<std::string, Pick> best;
    const auto conventionRank = [](const std::string& c) { return c == "opengl" ? 0 : c == "unknown" ? 1 : c == "directx" ? 2 : 0; };
    for (const std::string& rel : files) {
        const TextureMapKind k = classifyTextureMap(fs::path(rel).filename().string());
        if (k.role == "other") continue;
        const int rank = conventionRank(k.convention) * 10 + extensionRank(rel);
        Pick& p = best[k.role];
        if (p.file.empty() || rank < p.rank) p = Pick{rel, k.convention, rank};
    }
    const auto at = [&](const std::string& rel) { return setRel + "/" + rel; };
    json result;
    json maps = json::object();
    json warnings = json::array();
    for (const char* slot : {"baseColor", "normal", "height"}) {
        const auto it = best.find(slot);
        maps[slot] = it == best.end() ? json(nullptr) : json(at(it->second.file));
    }
    json ormFrom = json::object();
    if (const auto it = best.find("orm"); it != best.end()) {
        maps["orm"] = at(it->second.file);
    } else {
        maps["orm"] = nullptr;
        for (const char* part : {"ao", "roughness", "metalness"}) {
            if (const auto p = best.find(part); p != best.end()) ormFrom[part] = at(p->second.file);
        }
        if (!ormFrom.empty()) {
            warnings.push_back("AV Gen's orm map packs occlusion (R), roughness (G) and metalness (B) in one image: pack "
                               "these separate maps in Blender (Combine Color) or Designer before using them");
        }
    }
    json normal = json{{"file", nullptr}, {"convention", "none"}, {"flipGreen", false}, {"how", ""}};
    if (const auto it = best.find("normal"); it != best.end()) {
        const std::string& c = it->second.convention;
        normal["file"] = at(it->second.file);
        normal["convention"] = c;
        normal["flipGreen"] = c == "directx";
        if (c == "directx") {
            normal["how"] = "AV Gen reads OpenGL normals (green up); this one is DirectX (green down). Invert its green "
                            "channel before use (in Blender: Separate Color, Invert the green value, Combine Color), or "
                            "fetch the OpenGL file of the same set (NormalGL, nor_gl).";
            warnings.push_back("the only normal map is DirectX: flip its green channel to OpenGL before it goes on a material");
        } else if (c == "unknown") {
            normal["how"] = "the file name does not say its convention; ambientCG and Poly Haven both publish an OpenGL "
                            "(NormalGL, nor_gl) and a DirectX (NormalDX, nor_dx) file: use the OpenGL one, or look at the "
                            "map lit from above.";
            warnings.push_back("the normal map's convention is not named: check it is OpenGL (green up) before use");
        } else {
            normal["how"] = "OpenGL, as AV Gen reads it: no change.";
        }
    }
    for (const char* slot : {"baseColor", "normal", "height"}) {
        if (maps[slot].is_string() && lowered(fs::path(maps[slot].get<std::string>()).extension().string()) == ".exr") {
            warnings.push_back(std::string("the ") + slot + " map is an EXR: AV Gen's material maps read PNG or JPEG, so "
                               "convert it (Blender) before use");
        }
    }
    json unmapped = json::array();
    for (const std::string& rel : files) {
        const TextureMapKind k = classifyTextureMap(fs::path(rel).filename().string());
        const bool used = std::any_of(best.begin(), best.end(), [&](const auto& e) { return e.second.file == rel; });
        if (!used) unmapped.push_back(json{{"file", at(rel)}, {"role", k.role}, {"convention", k.convention}});
    }
    result = json{{"maps", maps}, {"ormFrom", ormFrom}, {"normal", normal}, {"warnings", warnings}, {"unused", unmapped}};
    return result;
}

CpuJobOutcome runTextureFetch(const TextureSetRequest& request, CpuJobContext& job) {
    CpuJobOutcome out;
    std::error_code ec;
    fs::create_directories(request.folder, ec);
    const auto names = reserveReferenceFolder(request.folder, request.base);
    if (!names) {
        out.error = jobError(ToolErrorCode::Unavailable, names.error());
        return out;
    }
    const fs::path setDir = names->image;
    const auto undo = [&] {
        fs::remove_all(setDir, ec);
        fs::remove(names->source, ec);
        fs::remove(request.folder, ec); // only when nothing else is in it
    };
    const auto relative = [&](const fs::path& p) { return p.lexically_relative(request.project).generic_string(); };
    std::size_t used = 0;
    json finalUrls = json::array();
    json shas = json::array();
    json dropped = json::array();
    std::vector<std::string> kept; // relative to the set folder
    std::string contentType;
    bool sawZip = false;
    for (std::size_t i = 0; i < request.urls.size(); ++i) {
        if (job.cancelled()) {
            undo();
            out.error = jobError(ToolErrorCode::Cancelled, "the fetch was cancelled", "call reference.fetch_texture_set again");
            return out;
        }
        job.progress(0.05 + 0.6 * static_cast<double>(i) / static_cast<double>(request.urls.size()), "fetching");
        assets::WebFetchPolicy policy = request.policy;
        policy.maxBytes = policy.maxTextureSetBytes > used ? policy.maxTextureSetBytes - used : 0;
        assets::WebFetchResult fetched;
        if (auto e = assets::fetchWeb(request.urls[i], policy, [&job] { return job.cancelled(); }, fetched)) {
            undo();
            ai::ToolError err = fetchError(*e);
            if (e->kind == "too-large") {
                err.recovery = "ask for a smaller resolution (1K, 2K or 4K): the set is capped at 200 MB in all";
            } else if (err.code == ToolErrorCode::PermissionDenied) {
                err.recovery = "fetch only from polyhaven.com, dl.polyhaven.org and ambientcg.com, from their own https download links";
            }
            out.error = std::move(err);
            return out;
        }
        used += fetched.body.size();
        finalUrls.push_back(fetched.finalUrl);
        contentType = fetched.contentType;
        const std::span<const std::uint8_t> bytes(fetched.body);
        const std::string sha = sha256Hex(bytes);
        shas.push_back(sha);
        const std::string container = assets::sniffImageContainer(bytes);
        const std::string_view data(reinterpret_cast<const char*>(fetched.body.data()), fetched.body.size());
        if (container == "zip") {
            sawZip = true;
            if (request.urls.size() > 1) {
                undo();
                out.error = jobError(ToolErrorCode::InvalidArguments,
                                     "one of the files is a .zip: a .zip is fetched alone, not with other files",
                                     "call again with just the .zip's URL, or with the set's image files");
                return out;
            }
            job.progress(0.7, "unpacking");
            const fs::path temp = request.folder / fmt::format(".fetch-{}-{}.zip", sha.substr(0, 16), ::getpid());
            if (auto r = writeFileAtomic(temp, data); !r) {
                undo();
                out.error = jobError(ToolErrorCode::Unavailable, fmt::format("cannot write the archive: {}", r.error().message));
                return out;
            }
            assets::ArchiveLimits limits;
            limits.maxTotalBytes = kTextureZipMaxTotal;
            limits.maxFileBytes = kTextureZipMaxFile;
            limits.maxEntries = kTextureZipMaxEntries;
            limits.maxDepth = 8;
            auto unpacked = assets::unpackArchive(temp, setDir, limits);
            fs::remove(temp, ec);
            if (!unpacked) {
                undo();
                out.error = jobError(ToolErrorCode::Unsupported, fmt::format("{}; nothing was saved", unpacked.error().message),
                                     "find another download of the set, or its image files one by one");
                return out;
            }
            for (const assets::ArchiveSkip& sk : unpacked->skipped) {
                dropped.push_back(json{{"name", sk.name}, {"why", sk.why}});
            }
            for (const fs::path& rel : unpacked->files) {
                std::string kind;
                if (const std::string why = imageKeepProblem(setDir / rel, kind); !why.empty()) {
                    fs::remove(setDir / rel, ec);
                    dropped.push_back(json{{"name", rel.generic_string()}, {"why", why}});
                } else {
                    kept.push_back(rel.generic_string());
                }
            }
        } else {
            // One image of the set (Poly Haven serves its maps one file each).
            const auto base = referenceBaseName(std::nullopt, request.urls[i]);
            std::string fileName = base ? *base : std::string("map");
            std::string urlLeaf = request.urls[i].substr(0, request.urls[i].find_first_of("?#"));
            urlLeaf = urlLeaf.substr(urlLeaf.rfind('/') + 1);
            const std::string ext = container == "jpeg" ? "jpg" : container;
            fs::create_directories(setDir, ec);
            const std::string label = urlLeaf.empty() ? fileName : urlLeaf;
            if (container != "png" && container != "jpeg" && container != "exr") {
                dropped.push_back(json{{"name", label},
                                       {"why", fmt::format("{}, not a PNG, JPEG or EXR image",
                                                           container.empty() ? std::string("not an image") : "a " + container + " file")}});
                continue;
            }
            std::string stem = fileName;
            for (int n = 2; fs::exists(setDir / (stem + "." + ext), ec) && n < 100; ++n) {
                stem = fmt::format("{}-{}", fileName, n);
            }
            const fs::path file = setDir / (stem + "." + ext);
            if (auto r = writeFileAtomic(file, data); !r) {
                undo();
                out.error = jobError(ToolErrorCode::Unavailable, fmt::format("cannot write the image: {}", r.error().message));
                return out;
            }
            std::string kind;
            if (const std::string why = imageKeepProblem(file, kind); !why.empty()) {
                fs::remove(file, ec);
                dropped.push_back(json{{"name", label}, {"why", why}});
            } else {
                kept.push_back(file.filename().string());
            }
        }
    }
    if (kept.empty()) {
        undo();
        out.error = jobError(ToolErrorCode::Unsupported,
                             "no PNG, JPEG or EXR image came back; nothing was saved",
                             "use the set's own download link (ambientCG's get?file=...-PNG.zip, or Poly Haven's image files)");
        return out;
    }
    job.progress(0.9, "saving");
    std::sort(kept.begin(), kept.end());
    const std::string setRel = relative(setDir);
    json mapping = mapTextureSet(setRel, kept);
    // The card shows the colour map when it is a PNG or JPEG.
    std::string cardImage;
    if (mapping["maps"]["baseColor"].is_string()) {
        const std::string c = mapping["maps"]["baseColor"].get<std::string>();
        if (extensionRank(c) < 2) cardImage = c;
    }
    json keptJson = json::array();
    for (const std::string& k : kept) keptJson.push_back(setRel + "/" + k);
    const json source{{"textureSet", true},
                      {"urls", request.urls},
                      {"finalUrls", finalUrls},
                      {"site", siteOf(finalUrls[0].get<std::string>())},
                      {"pageUrl", request.pageUrl},
                      {"licence", request.licence},
                      {"fetchedAt", isoNow()},
                      {"contentType", contentType},
                      {"bytes", used},
                      {"sha256", shas},
                      {"files", keptJson},
                      {"dropped", dropped},
                      {"maps", mapping["maps"]},
                      {"normalConvention", mapping["normal"]["convention"]},
                      {"cardImage", cardImage.empty() ? json(nullptr) : json(cardImage)},
                      {"purpose", request.purpose}};
    const std::string sourceText = source.dump(2) + "\n";
    if (auto r = writeFileAtomic(names->source, sourceText); !r) {
        undo();
        out.error = jobError(ToolErrorCode::Unavailable, fmt::format("cannot write the source note: {}", r.error().message));
        return out;
    }
    out.result = json{{"path", setDir.string()},
                      {"relativePath", setRel},
                      {"source", names->source.string()},
                      {"site", source.at("site")},
                      {"licence", request.licence},
                      {"files", keptJson},
                      {"dropped", dropped},
                      {"maps", mapping["maps"]},
                      {"ormFrom", mapping["ormFrom"]},
                      {"normal", mapping["normal"]},
                      {"unused", mapping["unused"]},
                      {"warnings", mapping["warnings"]},
                      {"bytes", used},
                      {"summary", fmt::format("saved {} image{} in {} ({} left out)", kept.size(), kept.size() == 1 ? "" : "s", setRel,
                                              dropped.size())}};
    out.outputs.push_back(json{{"path", setDir.string()}, {"bytes", used}});
    out.outputs.push_back(json{{"path", names->source.string()}, {"bytes", sourceText.size()}, {"sha256", sha256Hex(sourceText)}});
    (void)sawZip;
    return out;
}

// The name a set is saved under when none is given: ambientCG's "file=Moss001_2K-PNG.zip", else the URL's last part.
std::string textureNameSeed(const std::string& url) {
    if (const std::size_t q = url.find("file="); q != std::string::npos) {
        std::string v = url.substr(q + 5);
        v = v.substr(0, v.find_first_of("&#"));
        if (!v.empty()) return v;
    }
    return url;
}

ToolResult startTextureFetch(const json& args, ai::ToolContext& ctx) {
    Session* session = ctx.session();
    if (session == nullptr) {
        return ToolResult::failure(ToolErrorCode::FailedPrecondition, "'reference.fetch_texture_set' runs inside a session",
                                   "call it through api::Session::call");
    }
    TextureSetRequest request;
    request.policy = session->webFetchPolicy();
    if (request.policy.allowedHosts.empty()) {
        request.policy.allowedHosts = kTextureSetHosts;
    }
    const json& list = args.at("urls");
    if (!list.is_array() || list.empty() || list.size() > kTextureSetMaxUrls) {
        return ToolResult::failure(ToolErrorCode::InvalidArguments,
                                   fmt::format("urls holds 1 to {} https URLs: the set's .zip, or its image files", kTextureSetMaxUrls),
                                   "pass ambientCG's .zip link, or Poly Haven's image links for the maps you want", json{{"field", "urls"}});
    }
    for (const json& u : list) {
        if (!u.is_string()) {
            return ToolResult::failure(ToolErrorCode::InvalidArguments, "urls holds text", "", json{{"field", "urls"}});
        }
        request.urls.push_back(u.get<std::string>());
        if (const auto bad = assets::checkWebUrl(request.urls.back(), request.policy)) {
            const ai::ToolError e = fetchError(*bad);
            return ToolResult::failure(e.code, e.message,
                                       e.code == ToolErrorCode::PermissionDenied
                                           ? "fetch only from polyhaven.com, dl.polyhaven.org and ambientcg.com, from their own https download links"
                                           : "pass the set's full https URLs",
                                       json{{"field", "urls"}});
        }
    }
    const std::string seed = list.size() == 1 ? textureNameSeed(request.urls[0]) : std::string("texture set");
    const auto base = referenceFileBaseName(
        args.contains("name") ? std::optional<std::string>(args.at("name").get<std::string>()) : std::nullopt, seed);
    if (!base) {
        return ToolResult::failure(ToolErrorCode::InvalidArguments, base.error(),
                                   "pass a plain name such as \"moss floor\", or leave name out", json{{"field", "name"}});
    }
    request.base = *base;
    const auto licence = boundedText(args, "licence", 200, true);
    if (!licence) {
        return ToolResult::failure(ToolErrorCode::InvalidArguments, licence.error(),
                                   "say the licence the site gives the set (\"CC0\")", json{{"field", "licence"}});
    }
    request.licence = trim(*licence);
    const auto pageUrl = boundedText(args, "pageUrl", 2000, false);
    const auto purpose = boundedText(args, "purpose", 2000, false);
    if (!pageUrl || !purpose) {
        return ToolResult::failure(ToolErrorCode::InvalidArguments, !pageUrl ? pageUrl.error() : purpose.error());
    }
    request.pageUrl = *pageUrl;
    request.purpose = *purpose;
    request.project = ctx.paths().projectFolder();
    if (request.project.empty()) {
        return ToolResult::failure(ToolErrorCode::FailedPrecondition,
                                   "there is no project folder to save the textures in (the project has never been saved)",
                                   "save the project first (project.save_as), then fetch the set");
    }
    const auto folder = ctx.paths().forWrite((request.project / "references" / "textures").string());
    if (!folder) {
        return ToolResult::failure(folder.error());
    }
    request.folder = *folder;
    json jobRequest{{"urls", list}, {"name", request.base}};
    return startCpuJob(*session, "reference.fetch_texture_set", "fetch", std::move(jobRequest),
                       [request](CpuJobContext& job) { return runTextureFetch(request, job); });
}

} // namespace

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
    const json jobOutput = tool.definition.outputSchema;
    const ai::ToolAnnotations fetchAnnotations = tool.definition.annotations;
    registry.add(std::move(tool));

    ai::Tool file;
    file.definition.name = "reference.fetch_file";
    file.definition.title = "Fetch a model or animation file from the web";
    file.definition.description =
        "Download one model or animation file from the web into the open project's references/web/ folder, to adapt in "
        "Blender: a motion-capture .bvh, a .glb, a binary .fbx, or a .zip of them. Find it with web search and web "
        "fetch first; prefer CC0 or public-domain sources, never a site that needs a sign-in, never a paid store. Pass "
        "the file's own https URL (the download link, not the page), the page you found it on as `pageUrl`, and the "
        "licence the page gives it as `licence` (with `licenceUrl` and the licence's words as `licenceText` when the "
        "page has them). Saved as references/web/<name>.<glb|fbx|bvh> with <name>.source.json beside it, which keeps "
        "the URL, the URL after redirects, the page, the licence, when, the size and the sha256. A .zip is unpacked into "
        "references/web/<name>/, keeping only its GLB, FBX and BVH files that check out, their PNG and JPEG textures and "
        "text files; the note lists what was kept and left out. A CPU job: returns {job} at once; job.wait gives {path, "
        "relativePath, source, bytes, format, sha256, url, finalUrl, files?}. Only https, only public addresses, at most "
        "5 redirects, at most 100 MB; the format is read from the bytes, never the name, and anything else (a web page, "
        "an ASCII FBX, a .gltf with outside files) is refused with nothing saved. A name already taken gets -2, -3: "
        "nothing is overwritten. Needs a saved project.";
    file.definition.inputSchema = schema::object(
        {{"url", schema::string("The file's https URL (the download link)")},
         {"licence", schema::string("The licence the page gives the file: \"CC0 1.0\", \"public domain\", \"CC BY 4.0\"")},
         {"pageUrl", schema::string("The page the file was found on")},
         {"licenceUrl", schema::string("Where the licence is stated (the page's licence link)")},
         {"licenceText", schema::string("The licence's words as the page gives them (kept in the source note, at most "
                                        "20,000 characters)")},
         {"name", schema::string("The file name without extension (one plain name: letters, digits, spaces, - _ ( ) .); "
                                 "default: from the URL")},
         {"purpose", schema::string("What it is for, kept in the source note: \"a sit-down to retarget onto the "
                                    "sasquatch\"")}},
        {"url", "licence"});
    file.definition.outputSchema = jobOutput;
    file.definition.annotations = fetchAnnotations;
    file.definition.since = kApiLevel; // additive
    file.execute = startFileFetch;
    registry.add(std::move(file));
    {
        ai::Tool set;
        set.definition.name = "reference.fetch_texture_set";
        set.definition.title = "Fetch a CC0 texture set from Poly Haven or ambientCG";
        set.definition.description =
            "Download a CC0 PBR texture set (a moss, a forest floor, bark, rock) into the open project's "
            "references/textures/<name>/ folder: the fallback for when the person's material library and a Designer graph "
            "you could write do not fit. Only polyhaven.com, dl.polyhaven.org and ambientcg.com, from their own https "
            "download links, with no redirect to any other host. Pass one .zip (ambientCG: "
            "https://ambientcg.com/get?file=<Name>_2K-PNG.zip) or the set's image files one by one (Poly Haven, from its "
            "files API on dl.polyhaven.org: diff, nor_gl, arm or rough/ao/metal, disp). Prefer 2K, PNG, and the OpenGL "
            "normal map. Only PNG, JPEG and EXR images are kept (by their bytes); everything else in a zip is dropped and "
            "listed in `dropped`. Saved with references/textures/<name>.source.json (the URLs, the site, the licence you "
            "state, the date, what was kept and dropped) and shown to the person as a result card. The result maps the "
            "files to AV Gen's slots: `maps` {baseColor, normal, orm, height} (orm is Poly Haven's ARM; separate AO, "
            "roughness and metalness come as `ormFrom` to be packed), and `normal` says the convention: AV Gen reads "
            "OpenGL, a DirectX map is flagged with `flipGreen` and how to convert it. Use the height map with "
            "material.set_textures as `height` with a `heightDepth`. A CPU job: returns {job} at once; job.wait gives "
            "{path, relativePath, source, site, files, dropped, maps, ormFrom, normal, warnings}. At most 200 MB in all; "
            "https only, public addresses only, at most 5 redirects. A name already taken gets -2, -3. Needs a saved "
            "project and the session's network permission.";
        set.definition.inputSchema = schema::object(
            {{"urls", schema::array(schema::string("An https download link on polyhaven.com, dl.polyhaven.org or ambientcg.com"),
                                    "One .zip, or 1 to 12 image files of the set")},
             {"licence", schema::string("The licence the site gives the set, as the page states it: \"CC0\"")},
             {"pageUrl", schema::string("The set's page on the site")},
             {"name", schema::string("The set's folder name (one plain name: letters, digits, spaces, - _ ( ) .); default: from "
                                     "the URL")},
             {"purpose", schema::string("What it is for, kept in the source note: \"forest floor under the oak\"")}},
            {"urls", "licence"});
        set.definition.outputSchema = jobOutput;
        set.definition.annotations = fetchAnnotations;
        set.definition.since = kApiLevel; // additive
        set.execute = startTextureFetch;
        registry.add(std::move(set));
    }
    {
        ai::Tool board;
        board.definition.name = "reference.board";
        board.definition.title = "Make a reference board from saved reference images";
        board.definition.description =
            "Put 2 to 16 reference images you already saved (reference.fetch_image) on one picture, a board the person can "
            "open in Create and note: use it when you want to show a set of references together (the mood of a place, the "
            "variety of a plant). Saved as references/boards/<name>.png with <name>.source.json beside it, which keeps each "
            "image's path and the address it came from. Images are shrunk to 256 px tiles in a grid. A CPU job: returns "
            "{job} at once; job.wait gives {path, relativePath, source, width, height, images}. A name already taken gets "
            "-2, -3: nothing is overwritten. Needs a saved project.";
        board.definition.inputSchema = schema::object(
            {{"images", schema::array(schema::string("An image in the project's references/ folder, relative to the project"),
                                      "The images, in reading order (2 to 16)")},
             {"name", schema::string("The board's file name without extension (default: board)")},
             {"title", schema::string("What the board shows, kept in the note: \"mossy bark, three trees\"")},
             {"columns", schema::integer("Tiles per row, 1 to 8 (default: a near-square grid)", 0, 8)}},
            {"images"});
        board.definition.outputSchema =
            schema::object({{"job", schema::string("The job's id: job.wait for the result, job.status for progress, "
                                                   "job.cancel to stop")},
                            {"state", schema::string("queued")},
                            {"kind", schema::string("board")},
                            {"tool", schema::string("The tool that started it")}},
                           {"job", "state", "kind", "tool"}, true);
        ai::ToolAnnotations b;
        b.readOnly = false;
        b.mutatesProject = false; // a file beside the project, never its document
        b.mutatesSession = true;  // a job record
        b.idempotent = false;
        b.expensive = false;
        b.undoable = false;
        b.supportsCancellation = true;
        b.supportsProgress = true;
        b.deterministic = true;
        b.executionClass = ai::ExecutionClass::Job;
        b.permissions = {"write"};
        board.definition.annotations = ai::withLive(b, ai::LiveShow::Never, "making the picture competes with the live frame for the machine");
        board.definition.since = kApiLevel; // additive
        board.execute = startBoard;
        registry.add(std::move(board));
    }
}

} // namespace avgen::api
