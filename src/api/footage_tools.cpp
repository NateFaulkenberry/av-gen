#include "api/footage_tools.hpp"

#include "ai/agent_roles.hpp"
#include "ai/tool_api.hpp"
#include "ai/tool_context.hpp"
#include "api/cpu_jobs.hpp"
#include "api/light_repeats.hpp"
#include "api/light_steps.hpp"
#include "api/open_for_write.hpp"
#include "api/path_policy.hpp"
#include "api/picture_change.hpp"
#include "api/picture_tools.hpp"
#include "api/session.hpp"
#include "api/version.hpp"
#include "core/hash.hpp"
#include "footage/footage.hpp"
#include "footage/reader.hpp"
#include "footage/split.hpp"

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <deque>
#include <set>

namespace avgen::api {

namespace fs = std::filesystem;
using nlohmann::json;
namespace schema = ai::schema;
using ai::ToolErrorCode;
using ai::ToolResult;

std::string footageTime(double seconds) {
    const double tenths = std::round(std::max(0.0, seconds) * 10.0);
    const int whole = static_cast<int>(tenths / 10.0);
    return fmt::format("{}:{:04.1f}", whole / 60, tenths / 10.0 - 60.0 * (whole / 60));
}

std::string footageText(const footage::Info& i) {
    return fmt::format("{} long, {} x {}, {:.4g} pictures a second{}", footageTime(i.seconds), i.width, i.height, i.fps,
                       i.steady ? "" : " (varying)");
}

std::string footageDuration(double seconds) {
    if (seconds < 90.0) {
        return fmt::format("about {} seconds", static_cast<int>(std::max(10.0, std::ceil(seconds / 10.0) * 10.0)));
    }
    return fmt::format("about {} minutes", static_cast<int>(std::ceil(seconds / 60.0)));
}

namespace {

constexpr double kLooksPerSecond = 10.0;
constexpr double kLongestSplit = 600.0;
constexpr double kMostRead = 300.0; // seconds of footage in one request
constexpr std::size_t kMostClips = 12;
constexpr std::uint32_t kLookSide = 640;
constexpr std::uint32_t kCell = 240;
constexpr std::size_t kRowsPerSheet = 8;
constexpr int kPerRow = 6;
// A close look (consecutive pictures, or a part cut out): pictures large enough to judge, and so only a few to a sheet.
constexpr int kMostClose = 12;
constexpr std::uint32_t kCloseWide = 640;   // a picture's width on the sheet when it is wider than it is tall
constexpr std::uint32_t kCloseTall = 480;   // and when it is not
constexpr std::uint32_t kWholeSide = 16384; // read as large as the video is

ai::ToolError no(ToolErrorCode code, std::string message, std::string recovery = {}) {
    return ai::ToolError{code, std::move(message), std::move(recovery), nullptr};
}

json infoJson(const footage::Info& i) {
    json j{{"seconds", i.seconds}, {"width", i.width}, {"height", i.height}, {"fps", i.fps}, {"steadyRate", i.steady}, {"codec", i.codec}};
    if (i.hdr) {
        j["hdr"] = true;
    }
    return j;
}

bool plainName(const std::string& s) {
    return !s.empty() && s.size() <= 48 && std::isalnum(static_cast<unsigned char>(s.front())) != 0 &&
           std::ranges::all_of(s, [](unsigned char c) { return std::isalnum(c) != 0 || c == '-' || c == '_'; });
}

// A file's name as part of another's: what is not a letter or digit becomes a dash.
std::string asName(const std::string& stem) {
    std::string out;
    for (const char c : stem) {
        if (std::isalnum(static_cast<unsigned char>(c)) != 0) {
            out += c;
        } else if (!out.empty() && out.back() != '-') {
            out += '-';
        }
    }
    while (!out.empty() && out.back() == '-') {
        out.pop_back();
    }
    return out.empty() ? "video" : out.substr(0, 40);
}

struct Place { // what every one of the tools needs, judged on the host thread
    Session* session = nullptr;
    fs::path project;
    fs::path folder; // <project>/art/footage
    fs::path video;
    std::string told; // the video as it is named to the person and in notes
};

auto videoOf(const std::string& given, const fs::path& project, ai::ToolContext& ctx) {
    fs::path file(given);
    if (file.is_relative() && !given.starts_with("asset://")) {
        file = project / file;
    }
    return ctx.paths().forImport(file.string());
}

std::expected<Place, ToolResult> placeOf(const char* tool, const json& args, ai::ToolContext& ctx) {
    Place p;
    p.session = ctx.session();
    if (p.session == nullptr) {
        return std::unexpected(ToolResult::failure(ToolErrorCode::FailedPrecondition, fmt::format("'{}' runs inside a session", tool),
                                                   "call it through api::Session::call"));
    }
    p.project = ctx.paths().projectFolder();
    if (p.project.empty()) {
        return std::unexpected(ToolResult::failure(ToolErrorCode::FailedPrecondition,
                                                   "there is no project folder to work in (the project has never been saved)",
                                                   "save the project first (project.save_as)"));
    }
    const auto video = videoOf(args.at("file").get<std::string>(), p.project, ctx);
    if (!video) {
        return std::unexpected(ToolResult::failure(video.error()));
    }
    p.video = *video;
    std::error_code ec;
    const fs::path rel = p.video.lexically_relative(fs::weakly_canonical(p.project, ec));
    p.told = rel.empty() || *rel.begin() == ".." ? p.video.string() : rel.generic_string();
    const auto folder = ctx.paths().forWrite((p.project / "art" / "footage").string());
    if (!folder) {
        return std::unexpected(ToolResult::failure(folder.error()));
    }
    p.folder = *folder;
    return p;
}

std::string relativeTo(const fs::path& file, const fs::path& project) {
    std::error_code ec;
    return fs::weakly_canonical(file, ec).lexically_relative(fs::weakly_canonical(project, ec)).generic_string();
}

// Written through no link: the picture is made in a file of its own beside the target.
Result<void> putSheet(const fs::path& target, const std::vector<footage::SheetCell>& cells, std::uint32_t columns, std::uint32_t cellWidth) {
    std::error_code ec;
    fs::create_directories(target.parent_path(), ec);
    const fs::path part = target.parent_path() / (target.stem().string() + ".part.png");
    fs::remove(part, ec);
    if (auto w = footage::writeSheet(part, cells, columns, cellWidth); !w) {
        fs::remove(part, ec);
        return w;
    }
    fs::rename(part, target, ec);
    return ec ? Result<void>(fail("cannot write the sheet: {}", ec.message())) : Result<void>{};
}

// A sheet of pictures at `rows` of times.
Result<void> sheet(const fs::path& target, const fs::path& video, const std::vector<std::vector<double>>& rows, const std::vector<std::string>& heads,
                   std::uint32_t columns, const std::function<bool()>& cancelled) {
    std::vector<double> times;
    for (const auto& r : rows) {
        times.insert(times.end(), r.begin(), r.end());
    }
    if (cancelled()) {
        return fail("stopped");
    }
    const auto pictures = footage::stills(video, times, kCell * 2);
    if (!pictures) {
        return std::unexpected(pictures.error());
    }
    std::vector<footage::SheetCell> cells;
    std::size_t k = 0;
    for (std::size_t r = 0; r < rows.size(); ++r) {
        for (std::uint32_t c = 0; c < columns; ++c) {
            if (c < rows[r].size() && k < pictures->size()) {
                const std::string at = footageTime(rows[r][c]);
                cells.push_back({&(*pictures)[k++], c == 0 && !heads[r].empty() ? heads[r] + "  " + at : at});
            } else {
                cells.push_back({});
            }
        }
    }
    return putSheet(target, cells, columns, kCell);
}

json outputOf(const fs::path& file) {
    std::error_code ec;
    return json{{"path", file.string()}, {"bytes", fs::file_size(file, ec)}};
}

json readerJson() {
    const footage::ReaderCheck c = footage::checkReader(footage::readerFolder(), false);
    if (c.ready) {
        return json{{"ready", true}, {"secondsPerSecondOfFootage", std::round(footage::expectedRate(footage::readerCache()))}};
    }
    return json{{"ready", false}, {"why", "The reader of filmed takes is not set up. The person sets it up in Settings > Filmed takes."}};
}

// ---- footage.look ----

// The part of a picture to look at, 0 to 1 from its top-left corner.
struct Region {
    double x0 = 0.0, y0 = 0.0, x1 = 1.0, y1 = 1.0;
};

footage::Picture cut(const footage::Picture& in, const Region& r) {
    const auto pixel = [](double v, std::uint32_t side) { return static_cast<std::uint32_t>(std::clamp<long>(std::lround(v * side), 0, side)); };
    const std::uint32_t left = std::min(pixel(r.x0, in.width), in.width - 1);
    const std::uint32_t top = std::min(pixel(r.y0, in.height), in.height - 1);
    footage::Picture out;
    out.seconds = in.seconds;
    out.width = std::max(left + 1, pixel(r.x1, in.width)) - left;
    out.height = std::max(top + 1, pixel(r.y1, in.height)) - top;
    out.rgba.resize(std::size_t{out.width} * out.height * 4);
    for (std::uint32_t y = 0; y < out.height; ++y) {
        std::copy_n(in.rgba.begin() + static_cast<std::ptrdiff_t>((std::size_t{top + y} * in.width + left) * 4), std::size_t{out.width} * 4,
                    out.rgba.begin() + static_cast<std::ptrdiff_t>(std::size_t{y} * out.width * 4));
    }
    return out;
}

// The sheet of a close look: `pictures` in order, each with its label.
Result<void> closeSheet(const fs::path& target, const std::vector<footage::Picture>& pictures, const std::vector<std::string>& labels) {
    const bool wide = pictures.front().width > pictures.front().height;
    const auto columns = static_cast<std::uint32_t>(std::min<std::size_t>(pictures.size(), wide ? 3 : 4));
    std::vector<footage::SheetCell> cells;
    for (std::size_t k = 0; k < pictures.size(); ++k) {
        cells.push_back({&pictures[k], labels[k]});
    }
    cells.resize((cells.size() + columns - 1) / columns * columns);
    return putSheet(target, cells, columns, wide ? kCloseWide : kCloseTall);
}

// `name`.png in `folder`, with a number added until it is a file that is not there.
fs::path unused(const fs::path& folder, const std::string& name) {
    std::error_code ec;
    fs::path target = folder / (name + ".png");
    for (int n = 2; fs::exists(fs::symlink_status(target, ec)); ++n) {
        target = folder / fmt::format("{}-{}.png", name, n);
    }
    return target;
}

// ---- the light over time ----

constexpr std::uint32_t kLightSide = 320;   // what the light is measured on
constexpr double kLongestLight = 300.0;
constexpr std::uint32_t kLightWide = 1200;  // the picture of the light over time
constexpr std::size_t kLightDown = 90;      // its bands, from the top of the film to the bottom
constexpr std::size_t kLightAcross = 160;   // and from the left to the right
constexpr std::size_t kMostAreas = 12;

struct NamedPart {
    std::string name;
    Region part;
};

// The brightness of an 8-bit RGBA picture over part of it, 0-255.
float brightnessOf(const footage::Picture& p, const Region& r) {
    const auto pixel = [](double v, std::uint32_t side) { return static_cast<std::uint32_t>(std::clamp<long>(std::lround(v * side), 0, side)); };
    const std::uint32_t x0 = std::min(pixel(r.x0, p.width), p.width - 1);
    const std::uint32_t y0 = std::min(pixel(r.y0, p.height), p.height - 1);
    const std::uint32_t x1 = std::max(x0 + 1, pixel(r.x1, p.width));
    const std::uint32_t y1 = std::max(y0 + 1, pixel(r.y1, p.height));
    double sum = 0.0;
    for (std::uint32_t y = y0; y < y1; ++y) {
        sum += meanBrightness(std::span(p.rgba).subspan((std::size_t{y} * p.width + x0) * 4, std::size_t{x1 - x0} * 4));
    }
    return static_cast<float>(sum / (y1 - y0));
}

// Time from left to right, `bands` places of the film from top to bottom: each band against its own average of the second
// before and after, so that a dark place shows its light as clearly as a bright one. The ticks along the foot are seconds.
footage::Picture lightOverTime(const std::vector<float>& light, std::size_t bands, double fps, std::uint32_t bandHeight) {
    const std::size_t n = bands == 0 ? 0 : light.size() / bands;
    footage::Picture out;
    out.width = kLightWide;
    out.height = static_cast<std::uint32_t>(bands) * bandHeight + 10;
    out.rgba.assign(std::size_t{out.width} * out.height * 4, 255);
    const auto put = [&](std::uint32_t x, std::uint32_t y, std::uint8_t v) { std::fill_n(out.rgba.begin() + static_cast<std::ptrdiff_t>((std::size_t{y} * out.width + x) * 4), 3, v); };
    for (std::uint32_t x = 0; x < out.width; ++x) {
        for (std::uint32_t y = out.height - 10; y < out.height; ++y) {
            put(x, y, 0);
        }
    }
    const auto reach = static_cast<std::size_t>(std::max(1.0, std::round(fps)));
    std::vector<double> sums(n + 1);
    for (std::size_t b = 0; b < bands && n > 0; ++b) {
        for (std::size_t i = 0; i < n; ++i) {
            sums[i + 1] = sums[i] + static_cast<double>(light[i * bands + b]);
        }
        const auto mean = [&](std::size_t from, std::size_t to) { return (sums[to] - sums[from]) / static_cast<double>(to - from); };
        for (std::uint32_t x = 0; x < out.width; ++x) {
            const std::size_t from = std::min(n - 1, x * n / out.width);
            const std::size_t to = std::clamp((x + 1) * n / out.width, from + 1, n);
            const double around = mean(from > reach ? from - reach : 0, std::min(n, to + reach));
            const double v = 128.0 + 320.0 * (mean(from, to) - around) / std::max(around, 8.0);
            for (std::uint32_t k = 0; k < bandHeight; ++k) {
                put(x, static_cast<std::uint32_t>(b) * bandHeight + k, static_cast<std::uint8_t>(std::clamp(v, 0.0, 255.0)));
            }
        }
    }
    const double seconds = static_cast<double>(n) / fps;
    const double every = seconds > 120.0 ? 10.0 : 1.0;
    for (int s = 0; n > 0 && s * every < seconds; ++s) {
        const auto x = static_cast<std::uint32_t>(s * every / seconds * out.width);
        for (std::uint32_t y = out.height - (s % 10 == 0 ? 10 : 5); y < out.height; ++y) {
            for (std::uint32_t w = x; w < std::min(out.width, x + 2); ++w) {
                put(w, y, 255);
            }
        }
    }
    return out;
}

// The film from `from` to `end` measured: `result` gets `light`, and `target` the picture of it over time.
std::optional<ai::ToolError> measureLight(const Place& p, const footage::Info& info, double from, double end, const std::vector<NamedPart>& areas,
                                          const fs::path& target, CpuJobContext& job, json& result) {
    const double fps = std::min(info.fps, 60.0);
    std::vector<double> whole;
    std::vector<LightArea> lit;
    for (const NamedPart& a : areas) {
        lit.push_back({a.name, {}});
    }
    PictureChangeMeter meter(fps);
    std::vector<float> down;
    std::vector<float> across;
    std::size_t bandsDown = 0;
    std::size_t bandsAcross = 0;
    const double expected = std::max(1.0, (end - from) * fps);
    const auto took = footage::read(p.video, from, end, fps, kLightSide, [&](std::size_t k, const footage::Picture& shot) {
        whole.push_back(meanBrightness(shot.rgba));
        meter.add(shot.rgba, shot.width, shot.height);
        for (std::size_t i = 0; i < areas.size(); ++i) {
            lit[i].light.push_back(brightnessOf(shot, areas[i].part));
        }
        if (k == 0) {
            bandsDown = std::min<std::size_t>(kLightDown, shot.height);
            bandsAcross = std::min<std::size_t>(kLightAcross, shot.width);
        }
        for (std::size_t b = 0; b < bandsDown; ++b) {
            const double top = static_cast<double>(b) / static_cast<double>(bandsDown);
            down.push_back(brightnessOf(shot, Region{0.0, top, 1.0, top + 1.0 / static_cast<double>(bandsDown)}));
        }
        for (std::size_t b = 0; b < bandsAcross; ++b) {
            const double left = static_cast<double>(b) / static_cast<double>(bandsAcross);
            across.push_back(brightnessOf(shot, Region{left, 0.0, left + 1.0 / static_cast<double>(bandsAcross), 1.0}));
        }
        if (k % 30 == 0) {
            job.progress(std::min(0.9, 0.1 + 0.8 * static_cast<double>(k) / expected), "measuring the light");
        }
        return !job.cancelled();
    });
    if (job.cancelled()) {
        return no(ToolErrorCode::Cancelled, "the look was stopped");
    }
    if (!took || whole.size() < 2) {
        return no(ToolErrorCode::Unsupported, took ? std::string("there are fewer than two pictures there") : took.error().message);
    }
    const std::vector<footage::Picture> charts{lightOverTime(down, bandsDown, fps, 3), lightOverTime(across, bandsAcross, fps, 2)};
    const std::string span = fmt::format("{} to {}, a tick a second", footageTime(from), footageTime(end));
    if (auto made = putSheet(target, {{&charts[0], "top to bottom of the picture, " + span}, {&charts[1], "left (above) to right (below), " + span}}, 1, kLightWide); !made) {
        return no(ToolErrorCode::Unsupported, made.error().message);
    }
    json light{{"lightSteps", lightStepsJson(whole, from, fps)}, {"lightRepeats", lightRepeatsJson(meter.result().grid, from, fps)}};
    std::string line = lightStepsLine(light["lightSteps"]);
    for (const std::string& more : {lightRepeatsLine(light["lightRepeats"]),
                                    lit.empty() ? std::string{} : [&] {
                                        light["areas"] = lightInTurnJson(lit, fps);
                                        return light["areas"].is_object() ? light["areas"].at("says").get<std::string>() : std::string{};
                                    }()}) {
        line += (line.empty() || more.empty() ? "" : "; ") + more;
    }
    result["light"] = std::move(light);
    result["summary"] = fmt::format("{}, {}: {}. The light over time is in {}", p.told, span, line, relativeTo(target, p.project));
    return std::nullopt;
}

ToolResult startLook(const json& args, ai::ToolContext& ctx) {
    auto place = placeOf("footage.look", args, ctx);
    if (!place) {
        return std::move(place.error());
    }
    const double from = args.value("from", 0.0);
    const double to = args.value("to", 0.0);
    const bool consecutive = args.value("consecutive", false);
    std::optional<Region> part;
    if (const auto it = args.find("part"); it != args.end()) {
        const Region r{it->at("x0").get<double>(), it->at("y0").get<double>(), it->at("x1").get<double>(), it->at("y1").get<double>()};
        if (!(r.x0 >= 0.0 && r.y0 >= 0.0 && r.x1 <= 1.0 && r.y1 <= 1.0 && r.x1 > r.x0 && r.y1 > r.y0)) {
            return ToolResult::failure(ToolErrorCode::InvalidArguments, "the part of the picture is empty or outside it",
                                       "give x0 < x1 and y0 < y1, from 0 to 1 counted from the top left", json{{"field", "part"}});
        }
        part = r;
    }
    std::vector<NamedPart> areas;
    for (const json& a : args.value("areas", json::array())) {
        const Region r{a.at("x0").get<double>(), a.at("y0").get<double>(), a.at("x1").get<double>(), a.at("y1").get<double>()};
        if (!(r.x0 >= 0.0 && r.y0 >= 0.0 && r.x1 <= 1.0 && r.y1 <= 1.0 && r.x1 > r.x0 && r.y1 > r.y0)) {
            return ToolResult::failure(ToolErrorCode::InvalidArguments, fmt::format("area {} is empty or outside the picture", areas.size() + 1),
                                       "give x0 < x1 and y0 < y1, from 0 to 1 counted from the top left", json{{"field", "areas"}});
        }
        areas.push_back({a.value("name", fmt::format("area {}", areas.size() + 1)), r});
    }
    if (areas.size() == 1 || areas.size() > kMostAreas) {
        return ToolResult::failure(ToolErrorCode::InvalidArguments, fmt::format("{} areas: give 2 to {}", areas.size(), kMostAreas),
                                   "name the places in the order in which they should light up", json{{"field", "areas"}});
    }
    const bool light = args.value("light", false) || !areas.empty();
    if (light && (consecutive || part || args.contains("count"))) {
        return ToolResult::failure(ToolErrorCode::InvalidArguments, "`light` measures every frame of the whole picture; it does not go with count, consecutive or part",
                                   "make two calls", json{{"field", "light"}});
    }
    const bool close = consecutive || part.has_value();
    const int count = std::clamp(args.value("count", close ? 9 : 24), 1, close ? kMostClose : 60);
    // A reviewer writes only new pictures, in its own folder.
    const json& actor = ctx.actor();
    const bool reviewer = actor.is_object() && actor.value("role", std::string{}) == ai::kReviewerRole;
    fs::path looks = place->folder / "looks";
    if (reviewer) {
        const auto asked = ctx.paths().forWrite((place->project / fs::path(kReviewPictures) / "looks" / "look.png").string());
        if (!asked) {
            return ToolResult::failure(asked.error());
        }
        looks = asked->parent_path();
        if (auto refused = reviewerPictureRefusal(ctx, unused(looks, "look"))) {
            return ToolResult::failure(*refused);
        }
    }
    return startCpuJob(*place->session, "footage.look", "footage", args,
                       [p = *place, from, to, count, consecutive, part, close, looks, reviewer, light, areas](CpuJobContext& job) {
        CpuJobOutcome out;
        job.progress(0.05, "opening the video");
        const auto info = footage::inspect(p.video);
        if (!info) {
            out.error = no(ToolErrorCode::Unsupported, info.error().message, "ask the person for a video that plays on this Mac");
            return out;
        }
        const double end = to > 0.0 ? std::min(to, info->seconds) : info->seconds;
        if (from < 0.0 || from >= end) {
            out.error = no(ToolErrorCode::InvalidArguments, fmt::format("the video is {} long", footageTime(info->seconds)), "give from and to inside it");
            return out;
        }
        std::string name = fmt::format("{}-{:.0f}-{:.0f}", asName(p.video.stem().string()), from * 10.0, end * 10.0);
        if (light) {
            if (end - from > kLongestLight) {
                out.error = no(ToolErrorCode::InvalidArguments, fmt::format("that is {} of video; the light is measured over at most 5 minutes at a time", footageTime(end - from)),
                               "give from and to");
                return out;
            }
            const fs::path picture = reviewer ? unused(looks, name + "-light") : looks / (name + "-light.png");
            out.result = json{{"video", infoJson(*info)}, {"picture", picture.string()}, {"relativePath", relativeTo(picture, p.project)}};
            if (auto failed = measureLight(p, *info, from, end, areas, picture, job, out.result)) {
                out.error = std::move(failed);
                return out;
            }
            out.outputs.push_back(outputOf(picture));
            return out;
        }
        std::vector<double> times;
        std::vector<long> frames; // consecutive: which frame of the video each picture is, the first being 0
        if (consecutive) {
            const long total = std::max(1L, std::lround(info->seconds * info->fps));
            const long first = std::clamp(static_cast<long>(std::floor(from * info->fps + 1e-6)), 0L, total - 1);
            for (long f = first; f < std::min(total, first + count); ++f) {
                frames.push_back(f);
                times.push_back((static_cast<double>(f) + 0.5) / info->fps); // the middle of the frame's time on screen
            }
            name = fmt::format("{}-frames-{}-{}", asName(p.video.stem().string()), frames.front(), frames.back());
        } else {
            for (int k = 0; k < count; ++k) {
                times.push_back(from + (end - from) * (k + 0.5) / count);
            }
        }
        if (part) {
            name += fmt::format("-part-{:.0f}-{:.0f}-{:.0f}-{:.0f}", part->x0 * 100.0, part->y0 * 100.0, part->x1 * 100.0, part->y1 * 100.0);
        }
        const fs::path target = reviewer ? unused(looks, name) : looks / (name + ".png");
        const auto report = [&] {
            const std::string rel = relativeTo(target, p.project);
            std::string what = fmt::format("{} pictures from {} to {}", times.size(), footageTime(from), footageTime(end));
            out.result = json{{"video", infoJson(*info)}, {"picture", target.string()}, {"relativePath", rel}, {"times", times}, {"reader", readerJson()}};
            if (!frames.empty()) {
                out.result["frames"] = frames;
                what = fmt::format("frames {} to {}, every one in turn, from {}", frames.front(), frames.back(), footageTime(times.front()));
            }
            if (part) {
                what += ", one part of the picture cut out";
            }
            out.result["summary"] = fmt::format("{}: {}. {} in {}", p.told, footageText(*info), what, rel);
            out.outputs.push_back(outputOf(target));
        };
        if (close) {
            job.progress(0.2, "taking the pictures");
            std::vector<footage::Picture> pictures;
            std::vector<std::string> labels;
            const std::uint32_t side = part ? kWholeSide : kCloseWide * 2;
            const auto took = footage::readAt(p.video, times, side, [&](std::size_t k, const footage::Picture& shot) {
                pictures.push_back(part ? cut(shot, *part) : shot);
                labels.push_back(frames.empty() ? footageTime(times[k])
                                                : fmt::format("frame {}   {:.3f} s", frames[k], static_cast<double>(frames[k]) / info->fps));
                return !job.cancelled();
            });
            if (job.cancelled()) {
                out.error = no(ToolErrorCode::Cancelled, "the look was stopped");
            } else if (!took || pictures.empty()) {
                out.error = no(ToolErrorCode::Unsupported, took ? std::string("there is no picture there") : took.error().message);
            } else if (auto made = closeSheet(target, pictures, labels); !made) {
                out.error = no(ToolErrorCode::Unsupported, made.error().message);
            } else {
                report();
            }
            return out;
        }
        const auto columns = static_cast<std::uint32_t>(std::min(count, info->width > info->height ? 5 : 8));
        std::vector<std::vector<double>> rows;
        for (std::size_t k = 0; k < times.size(); k += columns) {
            rows.emplace_back(times.begin() + static_cast<std::ptrdiff_t>(k),
                              times.begin() + static_cast<std::ptrdiff_t>(std::min(times.size(), k + columns)));
        }
        job.progress(0.2, "taking the pictures");
        if (auto made = sheet(target, p.video, rows, std::vector<std::string>(rows.size()), columns, [&] { return job.cancelled(); }); !made) {
            out.error = job.cancelled() ? no(ToolErrorCode::Cancelled, "the look was stopped") : no(ToolErrorCode::Unsupported, made.error().message);
            return out;
        }
        report();
        return out;
    });
}

// ---- footage.split ----

json problemsJson(const std::vector<footage::Problem>& all) {
    json j = json::array();
    for (const footage::Problem& q : all) {
        j.push_back(json{{"from", std::round(q.from * 10.0) / 10.0}, {"to", std::round(q.to * 10.0) / 10.0}, {"why", q.why}});
    }
    return j;
}

ToolResult startSplit(const json& args, ai::ToolContext& ctx) {
    auto place = placeOf("footage.split", args, ctx);
    if (!place) {
        return std::move(place.error());
    }
    const double from = args.value("from", 0.0);
    const double to = args.value("to", 0.0);
    return startCpuJob(*place->session, "footage.split", "footage", args, [p = *place, from, to](CpuJobContext& job) {
        CpuJobOutcome out;
        job.progress(0.0, "opening the video");
        const auto info = footage::inspect(p.video);
        if (!info) {
            out.error = no(ToolErrorCode::Unsupported, info.error().message, "ask the person for a video that plays on this Mac");
            return out;
        }
        const double end = to > 0.0 ? std::min(to, info->seconds) : info->seconds;
        if (from < 0.0 || end - from < 1.0) {
            out.error = no(ToolErrorCode::InvalidArguments, fmt::format("the video is {} long", footageTime(info->seconds)), "give from and to inside it, at least a second apart");
            return out;
        }
        if (end - from > kLongestSplit) {
            out.error = no(ToolErrorCode::InvalidArguments, fmt::format("that is {} of video; at most 10 minutes are searched at a time", footageTime(end - from)),
                           "look over the whole video with footage.look, then search the part the person described with from and to");
            return out;
        }
        std::vector<footage::Look> looks;
        struct Before {
            footage::Grey grey;
            footage::Box box;
        };
        std::deque<Before> before;
        std::string trouble;
        const double expected = std::max(1.0, (end - from) * kLooksPerSecond);
        const auto read = footage::read(p.video, from, end, kLooksPerSecond, kLookSide, [&](std::size_t k, const footage::Picture& picture) {
            if (job.cancelled()) {
                return false;
            }
            auto seen = footage::findPerson(picture, true);
            if (!seen) {
                trouble = seen.error().message;
                return false;
            }
            footage::Look look{*seen, 0.0};
            Before now{footage::greyOf(picture, 160), seen->found ? seen->box : footage::Box{}};
            if (!before.empty()) {
                look.camera = footage::cameraShift(before.front().grey, before.front().box, now.grey, now.box);
            }
            if (!before.empty()) {
                look.change = footage::changed(before.back().grey, before.back().box, now.grey, now.box);
            }
            before.push_back(std::move(now));
            if (before.size() > static_cast<std::size_t>(kLooksPerSecond)) {
                before.pop_front();
            }
            looks.push_back(std::move(look));
            job.progress(0.9 * static_cast<double>(k + 1) / expected, fmt::format("looking for the actions, {} of {}", footageTime(from + static_cast<double>(k) / kLooksPerSecond), footageTime(end)));
            return true;
        });
        if (job.cancelled()) {
            out.error = no(ToolErrorCode::Cancelled, "the search was stopped", "call footage.split again");
            return out;
        }
        if (!read || !trouble.empty()) {
            out.error = no(ToolErrorCode::Unsupported, trouble.empty() ? read.error().message : trouble);
            return out;
        }
        if (looks.size() + 2 * static_cast<std::size_t>(kLooksPerSecond) < static_cast<std::size_t>(expected)) {
            out.warnings.push_back(fmt::format("the video breaks off at {}", footageTime(from + static_cast<double>(looks.size()) / kLooksPerSecond)));
        }
        const footage::Split found = footage::split(looks, kLooksPerSecond, static_cast<double>(info->width) / info->height);
        const double rate = footage::expectedRate(footage::readerCache());
        json parts = json::array();
        json tell = json::array(); // what the person should hear, in words
        for (const footage::Problem& q : found.problems) {
            tell.push_back(fmt::format("From {} to {}: {}", footageTime(q.from), footageTime(q.to), q.why));
        }
        std::vector<std::vector<double>> rows;
        std::vector<std::string> heads;
        for (const footage::Stretch& s : found.stretches) {
            const auto tenth = [](double v) { return std::round(v * 10.0) / 10.0; };
            json one{{"id", s.id}, {"from", tenth(s.from)}, {"to", tenth(s.to)}, {"kind", s.still ? "still" : "movement"},
                     {"movement", std::round(s.movement * 100.0) / 100.0}, {"fastest", std::round(s.peak * 100.0) / 100.0}, {"fastestAt", tenth(s.peakAt)},
                     {"travel", std::round(s.travel * 100.0) / 100.0}, {"startsCalm", s.calmStart}, {"endsCalm", s.calmEnd}, {"usable", s.usable}};
            if (!s.pauses.empty()) {
                json at = json::array();
                for (const double v : s.pauses) {
                    at.push_back(tenth(v));
                }
                one["pauses"] = std::move(at);
            }
            if (!s.like.empty()) {
                one["movesLike"] = s.like;
            }
            if (!s.problems.empty()) {
                one["problems"] = problemsJson(s.problems);
                if (s.useTo > s.useFrom) {
                    one["bestPart"] = json{{"from", tenth(s.useFrom)}, {"to", tenth(s.useTo)}};
                }
            }
            for (const footage::Jump& q : s.jumps) {
                const auto fine = [](double v) { return std::round(v * 100.0) / 100.0; };
                one["jumps"].push_back(json{{"from", fine(q.from)}, {"to", fine(q.to)}, {"height", fine(q.height)}});
                tell.push_back(fmt::format("Part {}: there is a jump at {}. The reading keeps the feet on the floor, so the take-off and the landing are set by hand", s.id, footageTime(q.from)));
            }
            for (const footage::Touch& q : s.touches) {
                one["hands"].push_back(json{{"from", tenth(q.from)}, {"to", tenth(q.to)}, {"on", q.on}});
                tell.push_back(fmt::format("Part {}: a hand seems to be on {} from {} to {}. A character of another build misses it, or goes in, until that hand is posed by hand", s.id, q.on,
                                           footageTime(q.from), footageTime(q.to)));
            }
            one["minutesToRead"] = std::max(1.0, std::ceil((s.to - s.from) * rate / 60.0));
            parts.push_back(std::move(one));
            std::vector<double> at;
            for (int k = 0; k < kPerRow; ++k) {
                at.push_back(s.from + (s.to - s.from) * (k + 0.5) / kPerRow);
            }
            rows.push_back(std::move(at));
            heads.push_back(fmt::format("#{}", s.id));
        }
        json sheets = json::array();
        for (std::size_t k = 0; k < rows.size(); k += kRowsPerSheet) {
            job.progress(0.9 + 0.1 * static_cast<double>(k) / static_cast<double>(rows.size()), "taking the pictures");
            const std::size_t last = std::min(rows.size(), k + kRowsPerSheet);
            const fs::path target = p.folder / "looks" / fmt::format("{}-parts-{:.0f}-{}.png", asName(p.video.stem().string()), from * 10.0, k / kRowsPerSheet + 1);
            const auto made = sheet(target, p.video, {rows.begin() + static_cast<std::ptrdiff_t>(k), rows.begin() + static_cast<std::ptrdiff_t>(last)},
                                    {heads.begin() + static_cast<std::ptrdiff_t>(k), heads.begin() + static_cast<std::ptrdiff_t>(last)}, kPerRow,
                                    [&] { return job.cancelled(); });
            if (job.cancelled()) {
                out.error = no(ToolErrorCode::Cancelled, "the search was stopped", "call footage.split again");
                return out;
            }
            if (!made) {
                out.warnings.push_back(made.error().message);
                continue;
            }
            sheets.push_back(relativeTo(target, p.project));
            out.outputs.push_back(outputOf(target));
        }
        const auto usable = std::ranges::count_if(found.stretches, [](const footage::Stretch& s) { return s.usable; });
        out.result = json{{"video", infoJson(*info)}, {"parts", parts}, {"problems", problemsJson(found.problems)}, {"cuts", found.cuts}, {"tell", tell}, {"sheets", sheets}, {"reader", readerJson()},
                          {"summary", fmt::format("{}: {} parts from {} to {}, {} of them usable", p.told, parts.size(), footageTime(from), footageTime(end), usable)}};
        return out;
    });
}

// ---- footage.read ----

struct Clip {
    std::string name;
    double from = 0.0;
    double to = 0.0;
};

ToolResult startRead(const json& args, ai::ToolContext& ctx) {
    auto place = placeOf("footage.read", args, ctx);
    if (!place) {
        return std::move(place.error());
    }
    const auto bad = [](std::string message, std::string recovery) {
        return ToolResult::failure(ToolErrorCode::InvalidArguments, std::move(message), std::move(recovery), json{{"field", "clips"}});
    };
    std::vector<Clip> clips;
    std::set<std::string> names;
    double total = 0.0;
    const json& list = args.at("clips");
    if (!list.is_array() || list.empty() || list.size() > kMostClips) {
        return bad(fmt::format("give 1 to {} clips", kMostClips), "read the ones the person asked for first");
    }
    for (const json& c : list) {
        Clip one{c.at("name").get<std::string>(), c.at("from").get<double>(), c.at("to").get<double>()};
        if (!plainName(one.name) || !names.insert(one.name).second) {
            return bad(fmt::format("'{}' is not a name for a clip, or is used twice", one.name.substr(0, 60)), "use letters, digits, - and _");
        }
        const double length = one.to - one.from;
        if (!(one.from >= 0.0) || !(length >= footage::kShortestClip) || !(length <= footage::kLongestClip)) {
            return bad(fmt::format("the clip '{}' is {:.1f} seconds long; a clip is {} to {}", one.name, length, footage::kShortestClip, footage::kLongestClip),
                       "cut a longer action at one of its pauses (footage.split gives them)");
        }
        total += length;
        clips.push_back(std::move(one));
    }
    if (total > kMostRead) {
        return bad(fmt::format("that is {} of footage; at most {} are read in one request", footageTime(total), footageTime(kMostRead)),
                   "read the clips the person asked for, not the whole video");
    }
    const footage::ReaderCheck check = footage::checkReader(footage::readerFolder(), false);
    if (!check.ready) {
        return ToolResult::failure(ToolErrorCode::FailedPrecondition,
                                   footage::readerFolder().empty() ? "the reader of filmed takes is not set up on this Mac"
                                                                   : fmt::format("the reader of filmed takes is not complete: {}", fmt::join(check.problems, "; ")),
                                   "tell the person: it is set up in Settings > Filmed takes. They read its licences and agree to them there; you cannot do it for them");
    }
    const double estimate = total * footage::expectedRate(footage::readerCache());
    ToolResult started = startCpuJob(*place->session, "footage.read", "footage", args, [p = *place, clips, total, reader = check.reader](CpuJobContext& job) {
        CpuJobOutcome out;
        const auto cancelled = [&] { return job.cancelled(); };
        job.progress(0.0, "checking the reader");
        const footage::ReaderCheck whole = footage::checkReader(footage::readerFolder(), true, cancelled);
        if (!job.cancelled() && !whole.ready) {
            out.error = no(ToolErrorCode::FailedPrecondition, fmt::format("the reader of filmed takes is not complete: {}", fmt::join(whole.problems, "; ")),
                           "tell the person: it is set up in Settings > Filmed takes");
            return out;
        }
        const auto info = footage::inspect(p.video);
        if (!info) {
            out.error = no(ToolErrorCode::Unsupported, info.error().message, "ask the person for a video that plays on this Mac");
            return out;
        }
        json made = json::array();
        json failed = json::array();
        double done = 0.0;
        for (std::size_t k = 0; k < clips.size() && !job.cancelled(); ++k) {
            const Clip& c = clips[k];
            const double length = c.to - c.from;
            const auto fault = [&](const std::string& why) { failed.push_back(json{{"name", c.name}, {"why", why}}); };
            if (c.to > info->seconds + 0.05) {
                fault(fmt::format("it ends at {}, after the video ({})", footageTime(c.to), footageTime(info->seconds)));
                done += length;
                continue;
            }
            footage::ReadRequest request{p.video, c.from, std::min(c.to, info->seconds), footage::readerCache()};
            const auto motion = footage::readClip(reader, request, cancelled, [&](double f, const std::string& what) {
                job.progress((done + length * f) / total, fmt::format("clip {} of {}, {}: {}", k + 1, clips.size(), c.name, what));
            });
            done += length;
            if (!motion) {
                if (!motion.error().cancelled) {
                    fault(motion.error().message);
                }
                continue;
            }
            // art/footage/<name>/, a new one each time: a take that was read is never written over.
            std::error_code ec;
            fs::create_directories(p.folder, ec);
            fs::path folder = p.folder / c.name;
            for (int n = 2; !fs::create_directory(folder, ec) && n < 1000; ++n) {
                if (ec) {
                    break;
                }
                folder = p.folder / fmt::format("{}-{}", c.name, n);
            }
            const std::string name = folder.filename().string();
            json note{{"name", name}, {"video", p.told}, {"from", request.from}, {"to", request.to}, {"frames", motion->frames}, {"fps", footage::kReadRate},
                      {"secondsToRead", std::round(motion->seconds)}, {"framesWithNobody", motion->unseen}, {"framesWithOthers", motion->crowded}};
            auto wrote = writeFileAtomic(folder / "motion.bvh", motion->bvh);
            if (wrote) {
                wrote = writeFileAtomic(folder / "take.json", note.dump(2) + "\n");
            }
            if (!wrote) {
                fault(fmt::format("it could not be saved: {}", wrote.error().message));
                continue;
            }
            note["motion"] = relativeTo(folder / "motion.bvh", p.project);
            note["secondsPerSecondOfFootage"] = std::round(10.0 * motion->seconds / length) / 10.0;
            if (motion->crowded * 5 > motion->frames) {
                out.warnings.push_back(fmt::format("{}: there is somebody else in the picture for {:.0f} % of it. The tallest was read: check that it is the right person all the way", name,
                                                   100.0 * static_cast<double>(motion->crowded) / static_cast<double>(motion->frames)));
            }
            if (motion->unseen * 10 > motion->frames) {
                out.warnings.push_back(fmt::format("{}: nobody was seen in {:.0f} % of it, and the motion there is a guess", name,
                                                   100.0 * static_cast<double>(motion->unseen) / static_cast<double>(motion->frames)));
            }
            made.push_back(std::move(note));
            out.outputs.push_back(outputOf(folder / "motion.bvh"));
        }
        if (job.cancelled()) {
            std::vector<std::string> kept;
            for (const json& m : made) {
                kept.push_back(m.at("name").get<std::string>());
            }
            out.error = no(ToolErrorCode::Cancelled, kept.empty() ? std::string("the reading was stopped") : fmt::format("the reading was stopped; these were already read and are kept: {}", fmt::join(kept, ", ")),
                           "call footage.read again for the rest");
            return out;
        }
        if (made.empty()) {
            out.error = no(ToolErrorCode::Unsupported, fmt::format("no clip could be read. {}: {}", failed.at(0).at("name").get<std::string>(), failed.at(0).at("why").get<std::string>()),
                           "tell the person what is wrong with the take, and how to film it again if it is the take");
            return out;
        }
        for (const json& f : failed) {
            out.warnings.push_back(fmt::format("{} was not read: {}", f.at("name").get<std::string>(), f.at("why").get<std::string>()));
        }
        out.result = json{{"clips", made}, {"failed", failed}, {"summary", fmt::format("read {} of {} clips from {}", made.size(), clips.size(), p.told)}};
        return out;
    });
    if (started.success) {
        started.value["estimateSeconds"] = std::round(estimate);
        started.value["estimate"] = footageDuration(estimate);
        started.summary = fmt::format("{} It should take {}.", started.summary, footageDuration(estimate));
    }
    return started;
}

// ---- footage.compare ----

constexpr double kLongestCompared = 120.0;

ToolResult startCompare(const json& args, ai::ToolContext& ctx) {
    auto place = placeOf("footage.compare", args, ctx);
    if (!place) {
        return std::move(place.error());
    }
    const auto film = videoOf(args.at("film").get<std::string>(), place->project, ctx);
    if (!film) {
        return ToolResult::failure(film.error());
    }
    const auto bad = [](const char* field, std::string message, std::string recovery) {
        return ToolResult::failure(ToolErrorCode::InvalidArguments, std::move(message), std::move(recovery), json{{"field", field}});
    };
    const std::string name = args.value("name", asName(film->stem().string()) + "-beside-take");
    if (!plainName(name)) {
        return bad("name", "a name is letters, digits, - and _, up to 48", "give another name");
    }
    std::vector<std::pair<double, double>> match;
    for (const json& m : args.at("match")) {
        if (!m.is_array() || m.size() != 2 || !m[0].is_number() || !m[1].is_number()) {
            return bad("match", "each entry is [second of the film, second of the video]", "for example [[0, 12.4]]");
        }
        const std::pair<double, double> pair{m[0].get<double>(), m[1].get<double>()};
        if (pair.first < 0.0 || pair.second < 0.0 || (!match.empty() && (pair.first <= match.back().first || pair.second < match.back().second))) {
            return bad("match", "the seconds of the film go up, and those of the video never go back", "leave out the entry that goes back");
        }
        match.push_back(pair);
    }
    if (match.empty()) {
        return bad("match", "it says nothing about where the two begin", "for example [[0, 12.4]]");
    }
    const auto preview = ctx.paths().forWrite((place->project / "art" / "preview").string());
    if (!preview) {
        return ToolResult::failure(preview.error());
    }
    return startCpuJob(*place->session, "footage.compare", "footage", args, [p = *place, film = fs::path(*film), folder = fs::path(*preview), name, match](CpuJobContext& job) {
        CpuJobOutcome out;
        job.progress(0.0, "opening the two films");
        for (const fs::path& f : {p.video, film}) {
            if (const auto i = footage::inspect(f); !i) {
                out.error = no(ToolErrorCode::Unsupported, i.error().message, "make the film with performance.look, kind film");
                return out;
            }
        }
        const footage::Info take = *footage::inspect(p.video);
        const footage::Info acted = *footage::inspect(film);
        const double fps = std::clamp(acted.fps, 12.0, 60.0);
        const double length = std::min(acted.seconds, kLongestCompared);
        // Outside the entries both run at the same speed; between two of them the video is stretched to fit.
        const auto of = [&](double t) {
            if (t <= match.front().first) {
                return match.front().second + t - match.front().first;
            }
            for (std::size_t k = 1; k < match.size(); ++k) {
                if (t < match[k].first) {
                    const auto& [a, u] = match[k - 1];
                    return u + (match[k].second - u) * (t - a) / (match[k].first - a);
                }
            }
            return match.back().second + t - match.back().first;
        };
        std::vector<double> left;
        std::vector<double> right;
        const auto count = static_cast<std::size_t>(std::max(1.0, std::floor(length * fps + 1.0e-6)));
        for (std::size_t k = 0; k < count; ++k) {
            const double t = static_cast<double>(k) / fps;
            right.push_back(t);
            left.push_back(std::clamp(of(t), 0.0, take.seconds));
        }
        if (left.back() - left.front() < 0.5 / fps && count > 1) {
            out.error = no(ToolErrorCode::InvalidArguments, fmt::format("the video is {} long, and `match` points outside it", footageTime(take.seconds)), "give seconds of the video, as footage.look shows them");
            return out;
        }
        std::error_code ec;
        fs::create_directories(folder, ec);
        const fs::path target = folder / (name + ".mp4");
        const fs::path part = folder / ("." + name + ".part.mp4");
        const auto made = footage::sideBySide(part, p.video, left, film, right, fps, 720, [&](double f) {
            job.progress(f, "putting the two side by side");
            return !job.cancelled();
        });
        if (!made) {
            fs::remove(part, ec);
            out.error = job.cancelled() ? no(ToolErrorCode::Cancelled, "the film was stopped") : no(ToolErrorCode::Unsupported, made.error().message);
            return out;
        }
        fs::rename(part, target, ec);
        if (ec) {
            out.error = no(ToolErrorCode::Internal, fmt::format("the film could not be put in art/preview: {}", ec.message()));
            fs::remove(part, ec);
            return out;
        }
        const std::string rel = relativeTo(target, p.project);
        const json file{{"path", rel}, {"bytes", fs::file_size(target, ec)}, {"sha256", sha256File(target).value_or(std::string())}};
        out.result = json{{"film", rel}, {"seconds", static_cast<double>(count) / fps}, {"fps", fps}, {"produced", json::array({file})},
                          {"summary", fmt::format("{}: the take and the character side by side, {}", rel, footageTime(length))}};
        out.outputs.push_back(outputOf(target));
        return out;
    });
}

} // namespace

void registerFootageTools(ai::ToolRegistry& registry) {
    ai::ToolAnnotations a;
    a.readOnly = false;
    a.mutatesProject = false; // files beside the project, never its document
    a.mutatesSession = true;  // a job record
    a.idempotent = false;
    a.expensive = true;
    a.undoable = false;
    a.supportsCancellation = true;
    a.supportsProgress = true;
    a.deterministic = false;
    a.executionClass = ai::ExecutionClass::Job;
    a.permissions = {"write"};
    const json jobOutput = schema::object({{"job", schema::string("The job's id: job.wait for the result, job.status for progress, job.cancel to stop")},
                                           {"state", schema::string("queued")},
                                           {"kind", schema::string("footage")},
                                           {"tool", schema::string("The tool that started it")}},
                                          {"job", "state", "kind", "tool"}, true);
    const json file = schema::string("The video, relative to the project (\"references/takes.mov\")");
    const auto add = [&](const char* name, const char* title, const char* description, json input, ai::ToolResult (*body)(const json&, ai::ToolContext&)) {
        ai::Tool t;
        t.definition.name = name;
        t.definition.title = title;
        t.definition.description = description;
        t.definition.inputSchema = std::move(input);
        t.definition.outputSchema = jobOutput;
        t.definition.annotations = ai::withLive(a, ai::LiveShow::Never, "working through video competes with the live frame for the machine");
        t.definition.since = kApiLevel;
        t.execute = body;
        registry.add(std::move(t));
    };
    add("footage.look", "Look at filmed footage",
        "Pictures from a video the person attached, with the time under each, on one sheet to Read: the whole video, or any part of it as closely as you like. Also its "
        "length, size and rate. To check how something moves, give `consecutive`: every frame in turn from `from`, so that a flash, a flicker or a pop shows between one "
        "picture and the next; give `part` to cut one part out of the full-size picture. Either makes fewer and larger pictures (at most 12). To check "
        "light that answers music, give `light`: every frame is measured. `lightRepeats` says how much of the picture brightens and dims twice a second or more, and "
        "where that reads as flashing; the picture shows the light over time, seconds from left to right and places from top to bottom: a slanted line is light that travels, "
        "upright stripes are light that comes on everywhere at once. For a wave, give `areas` too, in the order in which they should light: it says whether they do. "
        "A job: job.wait gives {video, "
        "picture, relativePath, times, reader}, `frames` with consecutive, or `light` {lightSteps, lightRepeats, areas}; `reader` says whether filmed takes can be read here and how long that takes.",
        schema::object({{"file", file},
                        {"from", schema::number("Start, in seconds (default: the beginning)", 0.0)},
                        {"to", schema::number("End, in seconds (default: the end)", 0.0)},
                        {"count", schema::integer("How many pictures (default 24, at most 60; with consecutive or part: 9, at most 12)", 1, 60)},
                        {"consecutive", schema::boolean("Every frame in turn, starting at `from` (`to` is not used)")},
                        {"part", schema::object({{"x0", schema::number("Left edge, 0 to 1", 0.0, 1.0)},
                                                 {"y0", schema::number("Top edge, 0 to 1", 0.0, 1.0)},
                                                 {"x1", schema::number("Right edge, 0 to 1", 0.0, 1.0)},
                                                 {"y1", schema::number("Bottom edge, 0 to 1", 0.0, 1.0)}},
                                                {"x0", "y0", "x1", "y1"})},
                        {"light", schema::boolean("Measure how the light changes from `from` to `to` (at most 5 minutes), in place of a sheet of pictures")},
                        {"areas", schema::array(schema::object({{"name", schema::string("What is there")},
                                                                {"x0", schema::number("Left edge, 0 to 1", 0.0, 1.0)},
                                                                {"y0", schema::number("Top edge, 0 to 1", 0.0, 1.0)},
                                                                {"x1", schema::number("Right edge, 0 to 1", 0.0, 1.0)},
                                                                {"y1", schema::number("Bottom edge, 0 to 1", 0.0, 1.0)}},
                                                               {"x0", "y0", "x1", "y1"}),
                                                "Places that should light one after another, 2 to 12, in that order; for a stretch in which the camera keeps them in place")}},
                       {"file"}),
        startLook);
    add("footage.split", "Find the actions in filmed footage",
        "Find where one person moves and where they are at rest in a video, on this Mac. Each part has its times, how much it moves, quiet moments to cut at, which other parts "
        "move alike (another try at the same thing), how long it would take to read, and why it cannot be used: the feet or head out of the picture, the person lost, two people, "
        "the camera moving. It also says where both feet leave the floor (`jumps`, with take-off, landing and height) and where a hand seems to rest on the floor or the body (`hands`). `tell` holds what the person should hear, in words: pass it on. A part never goes across a cut in an edited film (`cuts`). Sheets show each part in six pictures, with its number. It does not know what an action is: match the parts to the person's own description. At most 10 "
        "minutes at a time. A job: job.wait gives {video, parts, problems, tell, cuts, sheets, reader}.",
        schema::object({{"file", file},
                        {"from", schema::number("Start, in seconds (default: the beginning)", 0.0)},
                        {"to", schema::number("End, in seconds (default: the end)", 0.0)}},
                       {"file"}),
        startSplit);
    add("footage.read", "Read a character's motion from filmed footage",
        "Read the body's motion from chosen parts of a video of one person into art/footage/<name>/motion.bvh, for motion.add (and then `filmed` true on the clip in performance.build). It reads the body only: no fingers and no face. It works on this Mac with "
        "the network off, one clip at a time, and is SLOW (about a minute for each second of footage; footage.split gives the time measured here): tell the person which parts you chose and "
        "how long it will take before you start. A job with progress over the whole set: job.wait gives {clips, failed}. A clip that cannot be read does not stop the others.",
        schema::object({{"file", file},
                        {"clips", schema::array(schema::object({{"name", schema::string("What to call it: letters, digits, - and _")},
                                                                {"from", schema::number("Start, in seconds", 0.0)},
                                                                {"to", schema::number("End, in seconds: 0.5 to 60 after the start", 0.0)}},
                                                               {"name", "from", "to"}),
                                                "The parts to read (1 to 12, 5 minutes in all)")}},
                       {"file", "clips"}),
        startRead);
    add("footage.compare", "Show a take beside the character",
        "The person's take on the left and the character on the right in one silent film, in step, for the person to judge in the review viewer: art/preview/<name>.mp4. `film` is what "
        "performance.look made with kind film; `match` says which second of the video belongs to which second of it. For a clip used with `at`, `from` and `speed`, read from second V of the video: "
        "[[at, V + from]], and a second entry [at + 1, V + from + speed] when the speed is not 1. A job: job.wait gives {film, seconds}.",
        schema::object({{"file", file},
                        {"film", schema::string("The film of the character, relative to the project")},
                        {"match", schema::array(schema::array(schema::number("seconds"), "[second of the film, second of the video]", 2, 2), "Which moments belong together, in order: one entry is enough when both run at the same speed")},
                        {"name", schema::string("What to call the film (default: from the character's film)")}},
                       {"file", "film", "match"}),
        startCompare);
}

} // namespace avgen::api
