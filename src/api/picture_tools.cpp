// picture.crop, and where a reviewer's own pictures may go (ADR-3371). See picture_tools.hpp.

#include "api/picture_tools.hpp"

#include "ai/agent_roles.hpp"
#include "ai/tool_context.hpp"
#include "api/cpu_jobs.hpp"
#include "api/path_policy.hpp"
#include "api/session.hpp"
#include "api/version.hpp"
#include "assets/image.hpp"
#include "assets/studio_files.hpp"
#include "core/log.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>

namespace avgen::api {

namespace {

using ai::ToolError;
using ai::ToolErrorCode;
using ai::ToolResult;
using nlohmann::json;
namespace fs = std::filesystem;
namespace schema = ai::schema;

constexpr double kDefaultScale = 2.0;
constexpr double kMostScale = 4.0;
constexpr std::uint32_t kLongestSide = 2048; // an agent sees no more of a picture than about this
constexpr std::uintmax_t kLargestFile = 64ull * 1024 * 1024;

ToolError failureOf(ToolErrorCode code, std::string message, std::string recovery, json details = nullptr) {
    return *ToolResult::failure(code, std::move(message), std::move(recovery), std::move(details)).error;
}

// `child` is `parent` or below it, both already resolved.
bool inside(const fs::path& child, const fs::path& parent) {
    const auto [p, c] = std::mismatch(parent.begin(), parent.end(), child.begin(), child.end());
    return !parent.empty() && p == parent.end();
}

fs::path resolvedProject(const ai::ToolContext& ctx) {
    std::error_code ec;
    const fs::path folder = ctx.paths().projectFolder();
    return folder.empty() ? fs::path{} : fs::weakly_canonical(folder, ec);
}

struct CropRequest {
    fs::path file;
    fs::path folder; // <project>/renders/visual-review/crops
    fs::path project;
    double x0 = 0.0, y0 = 0.0, x1 = 1.0, y1 = 1.0;
    double scale = kDefaultScale;
};

// A name of its own in `folder`, made here ("x": refused when anything is at the name).
std::optional<fs::path> reserve(const fs::path& folder, const std::string& stem) {
    for (int n = 1; n < 10000; ++n) {
        const fs::path at = folder / fmt::format("{}-{}.png", stem, n);
        if (std::FILE* f = std::fopen(at.string().c_str(), "wbx"); f != nullptr) {
            std::fclose(f);
            return at;
        }
        std::error_code ec;
        if (!fs::exists(fs::symlink_status(at, ec))) {
            return std::nullopt; // not taken, and still not to be made: the folder cannot be written
        }
    }
    return std::nullopt;
}

CpuJobOutcome runCrop(const CropRequest& q, CpuJobContext& job) {
    CpuJobOutcome out;
    job.progress(0.1, "reading the picture");
    std::error_code ec;
    if (fs::file_size(q.file, ec) > kLargestFile || ec) {
        out.error = failureOf(ToolErrorCode::Unsupported, fmt::format("'{}' is over 64 MB", q.file.filename().string()), "crop a smaller picture");
        return out;
    }
    const auto image = assets::loadImage(q.file, true);
    if (!image || image->format == scene::TextureFormat::Rgba32Float || image->width == 0 || image->height == 0) {
        out.error = failureOf(ToolErrorCode::Unsupported,
                              fmt::format("'{}' does not read as a PNG or JPEG picture", q.file.filename().string()),
                              "name a .png or .jpg picture in the project");
        return out;
    }
    if (job.cancelled()) {
        out.error = failureOf(ToolErrorCode::Cancelled, "the crop was cancelled", "call picture.crop again");
        return out;
    }
    const auto w = image->width;
    const auto h = image->height;
    // Whole pixels, at least one each way.
    const auto left = std::min(w - 1, static_cast<std::uint32_t>(std::floor(q.x0 * w + 1e-6)));
    const auto top = std::min(h - 1, static_cast<std::uint32_t>(std::floor(q.y0 * h + 1e-6)));
    const auto right = std::clamp(static_cast<std::uint32_t>(std::ceil(q.x1 * w - 1e-6)), left + 1, w);
    const auto bottom = std::clamp(static_cast<std::uint32_t>(std::ceil(q.y1 * h - 1e-6)), top + 1, h);
    const std::uint32_t cw = right - left;
    const std::uint32_t ch = bottom - top;
    const double scale = std::min(q.scale, static_cast<double>(kLongestSide) / std::max(cw, ch));
    const auto ow = std::max(1u, static_cast<std::uint32_t>(std::lround(cw * scale)));
    const auto oh = std::max(1u, static_cast<std::uint32_t>(std::lround(ch * scale)));
    std::vector<std::uint8_t> px(static_cast<std::size_t>(ow) * oh * 4);
    // Bilinear between pixel centres, held at the crop's edge so nothing outside the part asked for bleeds in.
    const auto at = [&](std::uint32_t x, std::uint32_t y, std::size_t c) {
        return static_cast<double>(image->data[(static_cast<std::size_t>(top + y) * w + left + x) * 4 + c]);
    };
    for (std::uint32_t y = 0; y < oh; ++y) {
        const double sy = std::clamp((y + 0.5) * ch / oh - 0.5, 0.0, static_cast<double>(ch - 1));
        const auto ya = static_cast<std::uint32_t>(sy);
        const std::uint32_t yb = std::min(ya + 1, ch - 1);
        for (std::uint32_t x = 0; x < ow; ++x) {
            const double sx = std::clamp((x + 0.5) * cw / ow - 0.5, 0.0, static_cast<double>(cw - 1));
            const auto xa = static_cast<std::uint32_t>(sx);
            const std::uint32_t xb = std::min(xa + 1, cw - 1);
            for (std::size_t c = 0; c < 4; ++c) {
                const double upper = std::lerp(at(xa, ya, c), at(xb, ya, c), sx - xa);
                const double lower = std::lerp(at(xa, yb, c), at(xb, yb, c), sx - xa);
                px[(static_cast<std::size_t>(y) * ow + x) * 4 + c] = static_cast<std::uint8_t>(std::lround(std::lerp(upper, lower, sy - ya)));
            }
        }
    }
    job.progress(0.8, "saving");
    fs::create_directories(q.folder, ec);
    std::string stem = q.file.stem().string().substr(0, 80);
    std::ranges::replace_if(stem, [](char c) { return std::isalnum(static_cast<unsigned char>(c)) == 0 && c != '-' && c != '_'; }, '-');
    const auto made = reserve(q.folder, stem.empty() ? std::string("picture") : stem);
    if (!made) {
        out.error = failureOf(ToolErrorCode::Unavailable, "the crop could not be saved in the project", "check that the project folder can be written");
        return out;
    }
    if (const auto written = assets::writePng(*made, ow, oh, px); !written) {
        fs::remove(*made, ec);
        out.error = failureOf(ToolErrorCode::Unavailable, fmt::format("the crop could not be saved: {}", written.error().message),
                              "check that the project folder can be written");
        return out;
    }
    // ADR-3385: the automatic clean-up removes only what is recorded as Studio's own. Without the record the crop just stays.
    if (const auto noted = assets::noteStudioFile(q.project, *made); !noted) {
        log::warn("picture.crop: {}", noted.error().message);
    }
    out.result = json{{"path", made->string()},
                      {"relativePath", made->lexically_relative(q.project).generic_string()},
                      {"width", ow},
                      {"height", oh},
                      {"scale", scale},
                      {"pixels", json{{"x", left}, {"y", top}, {"width", cw}, {"height", ch}}}};
    out.outputs = json::array({json{{"path", made->string()}, {"bytes", static_cast<std::uint64_t>(fs::file_size(*made, ec))}}});
    return out;
}

ToolResult startCrop(const json& args, ai::ToolContext& ctx) {
    Session* session = ctx.session();
    if (session == nullptr) {
        return ToolResult::failure(ToolErrorCode::FailedPrecondition, "'picture.crop' runs inside a session", "call it through a session");
    }
    CropRequest q;
    q.project = resolvedProject(ctx);
    if (q.project.empty()) {
        return ToolResult::failure(ToolErrorCode::FailedPrecondition, "there is no project folder to save the crop in",
                                   "save the project first (project.save_as)");
    }
    const std::string given = args.at("file").get<std::string>();
    const auto file = ctx.paths().forRead(given);
    if (!file) {
        return ToolResult::failure(file.error());
    }
    std::error_code ec;
    if (!inside(*file, q.project)) {
        return ToolResult::failure(ToolErrorCode::PermissionDenied, fmt::format("'{}' is not in the project folder", given),
                                   "name a picture inside the project", json{{"field", "file"}});
    }
    if (!fs::is_regular_file(*file, ec)) {
        return ToolResult::failure(ToolErrorCode::NotFound, fmt::format("'{}' is not a file", given), "name a picture inside the project",
                                   json{{"field", "file"}});
    }
    q.file = *file;
    q.x0 = std::clamp(args.at("x0").get<double>(), 0.0, 1.0);
    q.y0 = std::clamp(args.at("y0").get<double>(), 0.0, 1.0);
    q.x1 = std::clamp(args.at("x1").get<double>(), 0.0, 1.0);
    q.y1 = std::clamp(args.at("y1").get<double>(), 0.0, 1.0);
    if (!(q.x1 > q.x0) || !(q.y1 > q.y0)) {
        return ToolResult::failure(ToolErrorCode::InvalidArguments, "the part to crop is empty",
                                   "x0 is left of x1 and y0 above y1, each 0 to 1 from the picture's top-left corner",
                                   json{{"field", q.x1 > q.x0 ? "y1" : "x1"}});
    }
    q.scale = std::clamp(args.value("scale", kDefaultScale), 1.0, kMostScale);
    const fs::path wanted = q.project / fs::path(kReviewPictures) / "crops";
    const auto folder = ctx.paths().forWrite(wanted.string()); // refuses a link on the way
    if (!folder) {
        return ToolResult::failure(folder.error());
    }
    q.folder = *folder;
    return startCpuJob(*session, "picture.crop", "crop",
                       json{{"file", given}, {"x0", q.x0}, {"y0", q.y0}, {"x1", q.x1}, {"y1", q.y1}, {"scale", q.scale}},
                       [q](CpuJobContext& job) { return runCrop(q, job); });
}

} // namespace

std::optional<ToolError> reviewerPictureRefusal(const ai::ToolContext& ctx, const fs::path& target) {
    const json& actor = ctx.actor();
    if (!actor.is_object() || actor.value("role", std::string{}) != ai::kReviewerRole) {
        return std::nullopt;
    }
    const fs::path project = resolvedProject(ctx);
    std::error_code ec;
    const bool there = fs::exists(fs::symlink_status(target, ec));
    if (!project.empty() && !there && target.extension() == ".png" && inside(target, project / fs::path(kReviewPictures))) {
        return std::nullopt;
    }
    return failureOf(ToolErrorCode::PermissionDenied,
                     there ? fmt::format("'{}' is there already, and a reviewer replaces nothing", target.filename().string())
                           : std::string("a reviewer's pictures have a folder of their own"),
                     fmt::format("give a new .png name under {}/, e.g. {}/view-1.png", kReviewPictures, kReviewPictures),
                     json{{"field", "path"}});
}

void registerPictureTools(ai::ToolRegistry& registry) {
    ai::Tool tool;
    tool.definition.name = "picture.crop";
    tool.definition.title = "Enlarge a part of a picture";
    tool.definition.description =
        "Cut a part out of a picture in the project (a still, a clip's frame, a reference) and save it enlarged, to look closely "
        "at it with Read. The part is given as 0 to 1 from the picture's top-left corner. Saved as a new PNG under "
        "renders/visual-review/crops/, which Studio's results leave out; the picture itself is not changed and nothing is "
        "overwritten. PNG and JPEG. A CPU job: returns {job} at once; job.wait gives {path, relativePath, width, height, scale, "
        "pixels}. To show the person a view, render it with render.capture instead.";
    tool.definition.inputSchema =
        schema::object({{"file", schema::string("The picture, relative to the project folder")},
                        {"x0", schema::number("Left edge of the part, 0 to 1")},
                        {"y0", schema::number("Top edge, 0 to 1")},
                        {"x1", schema::number("Right edge, 0 to 1")},
                        {"y1", schema::number("Bottom edge, 0 to 1")},
                        {"scale", schema::number("How much larger (default 2; the longest side stays under 2048 pixels)", 1.0, kMostScale)}},
                       {"file", "x0", "y0", "x1", "y1"});
    tool.definition.outputSchema =
        schema::object({{"job", schema::string("The job's id: job.wait for the result")},
                        {"state", schema::string("queued")},
                        {"kind", schema::string("crop")},
                        {"tool", schema::string("The tool that started it")}},
                       {"job", "state", "kind", "tool"}, true);
    ai::ToolAnnotations a;
    a.readOnly = false;
    a.mutatesProject = false; // a picture beside the project, never its document
    a.mutatesSession = true;  // a job record
    a.idempotent = false;
    a.undoable = false;
    a.supportsCancellation = true;
    a.supportsProgress = true;
    a.deterministic = true;
    a.executionClass = ai::ExecutionClass::Job;
    a.permissions = {"write"};
    tool.definition.annotations = ai::withLive(a, ai::LiveShow::Never, "making the picture competes with the live frame for the machine");
    tool.definition.since = kApiLevel; // additive
    tool.execute = startCrop;
    registry.add(std::move(tool));
}

} // namespace avgen::api
