#include "api/footage_tools.hpp"

#include "ai/tool_api.hpp"
#include "ai/tool_context.hpp"
#include "api/cpu_jobs.hpp"
#include "api/open_for_write.hpp"
#include "api/path_policy.hpp"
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

// A sheet of pictures at `rows` of times, written through no link. The picture is made in a file of its own beside it.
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
    std::error_code ec;
    fs::create_directories(target.parent_path(), ec);
    const fs::path part = target.parent_path() / (target.stem().string() + ".part.png");
    fs::remove(part, ec);
    if (auto w = footage::writeSheet(part, cells, columns, kCell); !w) {
        fs::remove(part, ec);
        return w;
    }
    fs::rename(part, target, ec);
    return ec ? Result<void>(fail("cannot write the sheet: {}", ec.message())) : Result<void>{};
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

ToolResult startLook(const json& args, ai::ToolContext& ctx) {
    auto place = placeOf("footage.look", args, ctx);
    if (!place) {
        return std::move(place.error());
    }
    const double from = args.value("from", 0.0);
    const double to = args.value("to", 0.0);
    const int count = std::clamp(args.value("count", 24), 1, 60);
    return startCpuJob(*place->session, "footage.look", "footage", args, [p = *place, from, to, count](CpuJobContext& job) {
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
        std::vector<double> times;
        for (int k = 0; k < count; ++k) {
            times.push_back(from + (end - from) * (k + 0.5) / count);
        }
        const auto columns = static_cast<std::uint32_t>(std::min(count, info->width > info->height ? 5 : 8));
        std::vector<std::vector<double>> rows;
        for (std::size_t k = 0; k < times.size(); k += columns) {
            rows.emplace_back(times.begin() + static_cast<std::ptrdiff_t>(k),
                              times.begin() + static_cast<std::ptrdiff_t>(std::min(times.size(), k + columns)));
        }
        job.progress(0.2, "taking the pictures");
        const fs::path target = p.folder / "looks" / fmt::format("{}-{:.0f}-{:.0f}.png", asName(p.video.stem().string()), from * 10.0, end * 10.0);
        if (auto made = sheet(target, p.video, rows, std::vector<std::string>(rows.size()), columns, [&] { return job.cancelled(); }); !made) {
            out.error = job.cancelled() ? no(ToolErrorCode::Cancelled, "the look was stopped") : no(ToolErrorCode::Unsupported, made.error().message);
            return out;
        }
        const std::string rel = relativeTo(target, p.project);
        out.result = json{{"video", infoJson(*info)}, {"picture", target.string()}, {"relativePath", rel}, {"times", times}, {"reader", readerJson()},
                          {"summary", fmt::format("{}: {}. {} pictures from {} to {} in {}", p.told, footageText(*info), count, footageTime(from), footageTime(end), rel)}};
        out.outputs.push_back(outputOf(target));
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
        "length, size and rate. A job: job.wait gives {video, picture, relativePath, times, reader}; `reader` says whether filmed takes can be read here and how long that takes.",
        schema::object({{"file", file},
                        {"from", schema::number("Start, in seconds (default: the beginning)", 0.0)},
                        {"to", schema::number("End, in seconds (default: the end)", 0.0)},
                        {"count", schema::integer("How many pictures (default 24)", 1, 60)}},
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
