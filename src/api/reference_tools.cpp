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
#include <fstream>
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
}

} // namespace avgen::api
