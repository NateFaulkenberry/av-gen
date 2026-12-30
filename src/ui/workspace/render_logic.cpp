#include "ui/workspace/render_logic.hpp"

#include "ui/workspace/result_viewer_logic.hpp"

#include <fmt/format.h>

#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>

namespace avgen::ui::workspace {

using nlohmann::json;

const char* outputKindName(RenderOutputKind k) {
    switch (k) {
    case RenderOutputKind::Png: return "png";
    case RenderOutputKind::Exr: return "exr";
    case RenderOutputKind::Video: return "video";
    }
    return "png";
}

const char* tierChoiceName(RenderTierChoice t) {
    switch (t) {
    case RenderTierChoice::Project: return "";
    case RenderTierChoice::Preview: return "preview";
    case RenderTierChoice::Realtime: return "realtime";
    case RenderTierChoice::High: return "high";
    case RenderTierChoice::Offline: return "offline";
    }
    return "";
}

std::string pathForForm(const std::string& chosen, const std::string& folder) {
    if (chosen.empty() || folder.empty()) {
        return chosen;
    }
    const std::filesystem::path c = std::filesystem::path(chosen).lexically_normal();
    const std::filesystem::path f = std::filesystem::path(folder).lexically_normal();
    const std::filesystem::path rel = c.lexically_relative(f);
    if (rel.empty() || rel == "." || *rel.begin() == "..") {
        return chosen;
    }
    return rel.generic_string();
}

std::string cannotSaveTo(const std::string& path) {
    return fmt::format("AV Gen can't save to {}. Choose another place.", path);
}

RenderForm inVideosFolder(RenderForm form, const std::filesystem::path& videos, const std::string& project, const std::string& stamp) {
    if (form.path.empty() && form.output == RenderOutputKind::Video && !videos.empty()) {
        form.path = form.personPath = (videos / fmt::format("{} {}.mp4", project.empty() ? "render" : project, stamp)).string();
    }
    return form;
}

OutputPlace outputPlace(const RenderForm& form, const std::filesystem::path& projectFolder, const std::filesystem::path& home) {
    namespace fs = std::filesystem;
    OutputPlace out;
    out.path = form.path;
    if (form.path.empty() || form.path != form.personPath || projectFolder.empty()) {
        return out;
    }
    const fs::path given = form.path.starts_with("~/") && !home.empty() ? home / form.path.substr(2) : fs::path(form.path);
    fs::path at = (given.is_absolute() ? given : projectFolder / given).lexically_normal();
    if (!at.has_filename()) {
        at = at.parent_path(); // "frames/" is "frames"
    }
    const fs::path inside = at.lexically_relative(projectFolder.lexically_normal());
    if (!inside.empty() && *inside.begin() != "..") {
        return out;
    }
    out.path = at.string();
    std::error_code ec;
    const bool video = form.output == RenderOutputKind::Video;
    const bool there = !video && fs::is_directory(at, ec);
    const fs::path mustExist = there ? at : at.parent_path();
    if (!fs::is_directory(mustExist, ec)) {
        out.problem = fmt::format("There is no folder {}.", mustExist.string());
    } else if (::access(mustExist.c_str(), W_OK) != 0 || (!video && !there && fs::exists(at, ec))) {
        out.problem = cannotSaveTo(at.string());
    } else {
        out.folder = video ? mustExist : at;
    }
    return out;
}

std::string clockLabel(double seconds) {
    const long total = static_cast<long>(std::lround(std::max(0.0, seconds)));
    return fmt::format("{}:{:02d}", total / 60, total % 60);
}

namespace {

std::string numberText(double v) {
    return fmt::format("{:g}", v);
}

} // namespace

BuiltRequest buildStartRequest(const RenderForm& form, double songSeconds, const std::string& stamp) {
    BuiltRequest out;
    double start = form.start;
    double end = form.end;
    if (form.wholeSong && form.take.empty()) {
        if (!(songSeconds > 0.0)) {
            out.problem = "The project has no audio, so there is no song to render: choose a range.";
            return out;
        }
        start = 0.0;
        end = songSeconds;
    }
    if (form.take.empty() && (!(start >= 0.0) || !(end > start))) {
        out.problem = "The range must start at 0 or later and end after it.";
        return out;
    }
    if (form.width < 0 || form.height < 0 || form.width > 16384 || form.height > 16384) {
        out.problem = "The size must be between 1 and 16384 pixels, or left as the project's.";
        return out;
    }
    if ((form.width == 0) != (form.height == 0)) {
        out.problem = "Set both the width and the height, or leave both as the project's.";
        return out;
    }
    if (form.fps < 0.0) {
        out.problem = "The frame rate must be positive, or left as the project's.";
        return out;
    }
    if (form.camera == RenderCameraChoice::Named && form.cameraName.empty()) {
        out.problem = "Choose which camera to render from.";
        return out;
    }
    const std::string outputName = outputKindName(form.output);
    std::string path = form.path;
    if (path.empty()) {
        path = "renders/render-" + stamp + (form.output == RenderOutputKind::Video ? ".mp4" : "");
    }
    if (form.output == RenderOutputKind::Video) {
        std::string ext = std::filesystem::path(path).extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (ext != ".mp4" && ext != ".mov") {
            out.problem = "A video goes to a .mp4 or .mov file.";
            return out;
        }
    }
    json args = {{"range", numberText(start) + ":" + numberText(end)},
                 {"output", outputName},
                 {"path", path},
                 {"history", start > 0.0 ? "seek" : "play"}};
    if (form.width > 0) {
        args["width"] = form.width;
        args["height"] = form.height;
    }
    if (form.fps > 0.0) {
        args["fps"] = form.fps;
    }
    if (const char* tier = tierChoiceName(form.tier); tier[0] != '\0') {
        args["tier"] = tier;
    }
    if (!form.take.empty()) { // the whole performance, through the film's own camera
        args.erase("range");
        args.erase("history");
        args["take"] = form.take;
        if (form.takeOffsetMs != 0.0) {
            args["offsetMs"] = form.takeOffsetMs;
        }
    }
    switch (form.take.empty() ? form.camera : RenderCameraChoice::Shot) {
    case RenderCameraChoice::Shot: break; // the film's director: the default
    case RenderCameraChoice::Viewport: args["camera"] = "viewport"; break;
    case RenderCameraChoice::Named: args["camera"] = json{{"name", form.cameraName}}; break;
    }
    if (start > 0.0 && form.take.empty()) {
        args["preRoll"] = form.preRoll;
    }
    std::string rendererName = "Raster";
    if (form.renderer == RendererChoice::Hybrid) {
        rendererName = "Hybrid";
        args["renderer"] = "hybrid";
        json trace = json::object();
        if (form.samples > 0) {
            trace["samples"] = form.samples;
        }
        if (form.bounces > 0) {
            trace["bounces"] = form.bounces;
        }
        if (form.denoiseOverride) {
            trace["denoise"] = form.denoise;
        }
        if (!trace.empty()) {
            args["pathtrace"] = std::move(trace);
        }
    }
    std::string kind = form.output == RenderOutputKind::Png ? "PNG" : form.output == RenderOutputKind::Exr ? "EXR" : "video";
    out.label = form.take.empty()
                    ? fmt::format("{}-{} {}, {}", clockLabel(start), clockLabel(end), kind, rendererName)
                    : fmt::format("{} {}, {}", form.take, kind, rendererName);
    out.args = std::move(args);
    return out;
}

// ---- the queue ----

std::uint64_t RenderQueue::add(const RenderForm& form, std::string label) {
    QueuedRender q;
    q.id = nextId_++;
    q.form = form;
    q.label = std::move(label);
    entries_.push_back(std::move(q));
    return entries_.back().id;
}

void moveForm(RenderForm& form, const FolderMove& move) {
    (void)move.apply(form.path);
    (void)move.apply(form.personPath);
}

void RenderQueue::projectMoved(const FolderMove& move) {
    for (QueuedRender& q : entries_) {
        moveForm(q.form, move);
    }
}

void RenderQueue::remove(std::uint64_t id) {
    std::erase_if(entries_, [id](const QueuedRender& q) { return q.id == id; });
    if (entries_.empty()) {
        running_ = false;
    }
}

void RenderQueue::clear() {
    entries_.clear();
    running_ = false;
}

std::optional<QueuedRender> RenderQueue::take() {
    if (entries_.empty()) {
        running_ = false;
        return std::nullopt;
    }
    QueuedRender q = std::move(entries_.front());
    entries_.pop_front();
    if (entries_.empty()) {
        running_ = false;
    }
    return q;
}

bool queueDue(const RenderQueue& queue, const QueueFacts& facts) {
    return queue.running() && !queue.empty() && facts.submitEnabled && !facts.callInFlight && facts.ownUnfinished == 0;
}

std::size_t ownUnfinishedRenders(const std::vector<session::JobEntry>& jobs) {
    std::size_t n = 0;
    for (const session::JobEntry& e : jobs) {
        if (e.origin == session::JobOrigin::Operator && !e.job.finished() &&
            (e.job.tool == "render.start" || e.job.tool == "render.capture")) {
            ++n;
        }
    }
    return n;
}

// ---- jobs ----

JobRow describeJob(const session::JobEntry& entry) {
    const session::JobView& j = entry.job;
    JobRow row;
    row.id = j.id;
    const std::string who = entry.source.empty() ? std::string(session::jobOriginName(entry.origin)) : entry.source;
    const std::string what = j.tool == "render.capture" ? "capture" : j.tool == "render.start" ? "render"
                             : j.tool.empty()                                                 ? j.kind
                                                                                              : j.tool;
    row.title = who + ": " + what;
    row.progress = std::clamp(j.progress, 0.0, 1.0);
    if (j.framesTotal > 0) {
        row.detail = fmt::format("{} / {} frames", j.framesDone, j.framesTotal);
    }
    switch (j.state) {
    case api::JobState::Succeeded:
        row.tone = JobTone::Done;
        row.status = "done";
        break;
    case api::JobState::Failed:
        row.tone = JobTone::Failed;
        row.status = "failed" + (j.errorMessage.empty() ? std::string() : ": " + j.errorMessage);
        break;
    case api::JobState::Cancelled:
        row.tone = JobTone::Cancelled;
        row.status = "cancelled";
        break;
    case api::JobState::Queued:
    case api::JobState::Preparing:
    case api::JobState::Running:
        if (j.heldOrWaiting()) {
            // A state, never a failure: the show, the GPU lock or the writer holds it.
            row.tone = j.phase.starts_with("held") || j.phase.starts_with("paused") ? JobTone::Held : JobTone::Waiting;
            row.status = j.phase;
        } else if (j.state == api::JobState::Queued) {
            row.tone = JobTone::Waiting;
            row.status = "queued";
        } else {
            row.tone = JobTone::Running;
            row.showProgress = true;
            row.status = fmt::format("{} {}%", j.phase.empty() ? std::string("running") : j.phase,
                                     static_cast<int>(std::lround(row.progress * 100.0)));
        }
        break;
    }
    if (!j.finished()) {
        // `job.cancel` is the operator session's: another table's job is stopped where it was started.
        if (entry.origin == session::JobOrigin::Operator) {
            row.canCancel = !j.cancelRequested;
            if (j.cancelRequested) {
                row.status += " (cancelling)";
            }
        } else {
            row.cancelHint = "Stop it in Create";
        }
    }
    return row;
}

std::vector<JobRow> jobRows(const std::vector<session::JobEntry>& jobs, std::size_t limit) {
    std::vector<JobRow> out;
    // Unfinished jobs first (oldest first within them: the order they will run), then the ended ones, newest first.
    for (const session::JobEntry& e : jobs) {
        if (!e.job.finished()) {
            out.push_back(describeJob(e));
        }
    }
    for (auto it = jobs.rbegin(); it != jobs.rend(); ++it) {
        if (it->job.finished()) {
            out.push_back(describeJob(*it));
        }
    }
    if (out.size() > limit) {
        out.resize(limit);
    }
    return out;
}

// ---- outputs ----

OutputStanding standingOf(const ResultCard& card) {
    if (!card.currentKnown) {
        return OutputStanding::Unknown;
    }
    if (card.tier.empty() && card.history.empty() && !card.current) {
        return OutputStanding::Unknown; // no provenance was recorded: it is not "older", it is unknown
    }
    return card.current ? OutputStanding::Current : OutputStanding::Older;
}

std::string standingLabel(const ResultCard& card) {
    std::string out;
    if (!card.present) {
        out = "file missing";
    }
    switch (standingOf(card)) {
    case OutputStanding::Current: out += out.empty() ? "current" : ", current"; break;
    case OutputStanding::Older: out += out.empty() ? "older version" : ", older version"; break;
    case OutputStanding::Unknown: break;
    }
    return out;
}

std::string revealFile(const ResultCard& card) {
    if (!card.video.empty()) {
        return card.video;
    }
    return card.image;
}

bool canReview(const ResultCard& card) {
    return card.present && !card.image.empty();
}

ReviewPair reviewPairFor(const std::vector<ResultCard>& cards, const ResultCard& card) {
    ReviewPair out;
    out.a = card.job;
    const bool wantCurrent = standingOf(card) == OutputStanding::Older;
    for (const ResultCard& other : cards) {
        if (other.job == card.job || !canReview(other)) {
            continue;
        }
        const OutputStanding s = standingOf(other);
        if (wantCurrent ? s == OutputStanding::Current : s == OutputStanding::Older) {
            out.b = other.job;
            return out;
        }
    }
    return out;
}

// ---- the renderers ----

HybridInfo parseHybridInfo(const json& result) {
    HybridInfo info;
    if (!result.is_object()) {
        return info;
    }
    const auto list = result.find("renderers");
    if (list == result.end() || !list->is_array()) {
        return info;
    }
    for (const json& r : *list) {
        if (!r.is_object() || r.value("id", std::string()) != "hybrid") {
            continue;
        }
        info.known = true;
        if (const auto d = r.find("defaults"); d != r.end() && d->is_object()) {
            info.samples = d->value("samples", info.samples);
            info.bounces = d->value("bounces", info.bounces);
            info.denoise = d->value("denoise", info.denoise);
        }
        if (const auto d = r.find("denoise"); d != r.end() && d->is_object()) {
            info.denoiseAvailable = d->value("available", true);
        }
        if (const auto s = r.find("settings"); s != r.end() && s->is_object()) {
            if (const auto props = s->find("properties"); props != s->end() && props->is_object()) {
                const auto range = [&](const char* key, int& lo, int& hi) {
                    if (const auto p = props->find(key); p != props->end() && p->is_object()) {
                        lo = p->value("minimum", lo);
                        hi = p->value("maximum", hi);
                    }
                };
                range("samples", info.samplesMin, info.samplesMax);
                range("bounces", info.bouncesMin, info.bouncesMax);
            }
        }
        break;
    }
    return info;
}

} // namespace avgen::ui::workspace
