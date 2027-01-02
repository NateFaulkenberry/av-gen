#include "app/project_cleaner.hpp"

#include "api/project_places.hpp"

#include "assets/image.hpp"
#include "assets/texture_cache_store.hpp"
#include "assets/video_reader.hpp"
#include "core/log.hpp"

#include <algorithm>
#include <cmath>
#include <exception>
#include <utility>

namespace avgen::app::cleanup {

namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kSmallSide = 1280;
constexpr int kSmallQuality = 82;
constexpr double kRetrySeconds = 60.0;

// Each output pixel is the mean of the source pixels it covers.
Result<void> writeSmall(std::uint32_t w, std::uint32_t h, const std::vector<std::uint8_t>& rgba, const fs::path& to) {
    if (w == 0 || h == 0 || rgba.size() != std::size_t{w} * h * 4) {
        return fail("the picture is empty");
    }
    const std::uint32_t side = std::max(w, h);
    const auto scaled = [&](std::uint32_t v) {
        return side <= kSmallSide ? v : std::max(1u, static_cast<std::uint32_t>(std::uint64_t{v} * kSmallSide / side));
    };
    const std::uint32_t ow = scaled(w), oh = scaled(h);
    std::vector<std::uint8_t> out(std::size_t{ow} * oh * 4, 255);
    for (std::uint32_t y = 0; y < oh; ++y) {
        const auto y0 = static_cast<std::uint32_t>(std::uint64_t{y} * h / oh);
        const auto y1 = std::max(y0 + 1, static_cast<std::uint32_t>((std::uint64_t{y} + 1) * h / oh));
        for (std::uint32_t x = 0; x < ow; ++x) {
            const auto x0 = static_cast<std::uint32_t>(std::uint64_t{x} * w / ow);
            const auto x1 = std::max(x0 + 1, static_cast<std::uint32_t>((std::uint64_t{x} + 1) * w / ow));
            std::uint64_t sum[3] = {};
            for (std::uint32_t sy = y0; sy < y1; ++sy) {
                for (std::uint32_t sx = x0; sx < x1; ++sx) {
                    const std::uint8_t* p = &rgba[(std::size_t{sy} * w + sx) * 4];
                    for (std::size_t c = 0; c < 3; ++c) {
                        sum[c] += p[c];
                    }
                }
            }
            const std::uint64_t n = std::uint64_t{y1 - y0} * (x1 - x0);
            for (std::size_t c = 0; c < 3; ++c) {
                out[(std::size_t{y} * ow + x) * 4 + c] = static_cast<std::uint8_t>((sum[c] + n / 2) / n);
            }
        }
    }
    return assets::writeJpeg(to, ow, oh, out, kSmallQuality);
}

std::string pausedWords(const Facts& facts) {
    if (facts.problems.empty()) {
        return {};
    }
    const bool history = std::ranges::any_of(facts.problems, [](const std::string& p) { return p.find("history of requests") != std::string::npos; });
    return history ? "Clean-up is paused for this project: part of its history can't be read."
                   : "Clean-up is paused for this project: one of its files can't be read.";
}

} // namespace

Result<void> writeSmallCopy(const fs::path& picture, const fs::path& to) {
    const auto image = assets::loadImage(picture, true);
    if (!image) {
        return std::unexpected(image.error());
    }
    if (image->format == scene::TextureFormat::Rgba32Float) {
        return fail("not a picture with 8 bits a channel");
    }
    return writeSmall(image->width, image->height, image->data, to);
}

Result<void> writeClipFrame(const fs::path& clip, double seconds, const fs::path& to) {
    auto reader = assets::openVideoReader(clip);
    if (!reader) {
        return std::unexpected(reader.error());
    }
    const assets::VideoStreamInfo& info = (*reader)->info();
    if (info.frames == 0 || !(info.fps > 0.0)) {
        return fail("the clip has no frames");
    }
    const auto at = std::min(info.frames - 1, static_cast<std::uint64_t>(std::llround(std::max(0.0, seconds) * info.fps)));
    const auto frame = assets::readVideoFrame(**reader, at);
    if (!frame) {
        return std::unexpected(frame.error());
    }
    return writeSmall(frame->width, frame->height, frame->rgba, to);
}

ProjectCleaner::ProjectCleaner(Hooks hooks) : hooks_(std::move(hooks)) {}

ProjectCleaner::~ProjectCleaner() {
    if (work_ != nullptr) {
        work_->stop = true;
    }
}

std::optional<RunReport> ProjectCleaner::takeReport() { return std::exchange(report_, std::nullopt); }

void ProjectCleaner::moved(const FolderMove& move) {
    if (project_.empty() || !move.apply(project_)) {
        return;
    }
    loose_ = api::sharedPlace(project_);
    links_ = {};
    if (work_ != nullptr) {
        work_->stop = true; // it looked under the old name; what is left is done from a new look
        work_->project = project_;
    }
}

void ProjectCleaner::service(const Conditions& given) {
    Conditions c = given;
    if (c.project != project_) {
        project_ = c.project;
        loose_ = !project_.empty() && api::sharedPlace(project_);
        due_ = false; // a round of the project before
        texturesDue_ = assetsDue_ = !c.project.empty();
        links_ = {};
        paused_ = loose_ ? "Clean-up is paused: this project needs a folder of its own." : "";
        notBefore_ = 0.0;
        quietSince_ = -1.0;
        if (work_ != nullptr) {
            work_->stop = true;
        }
    }
    c.writable = c.writable && !loose_; // ADR-3457: nothing is read or removed in a folder that holds far more
    if (!c.quiet) {
        quietSince_ = -1.0;
    } else if (quietSince_ < 0.0) {
        quietSince_ = c.now;
    }
    if (!c.enabled) {
        due_ = false;
    }
    if (work_ != nullptr) {
        if (!c.quiet || !c.writable || c.state != startedAt_ || (!c.enabled && !work_->textures)) {
            work_->stop = true;
        }
        if (work_->done) {
            collect(c);
        }
        return;
    }
    const bool quiet = c.quiet && c.now - quietSince_ >= c.quietSeconds;
    if (due_ && !c.project.empty()) {
        note(loose_                     ? "this project is not cleaned up: it has no folder of its own"
             : !c.writable              ? "this project is not cleaned up: it is an example, or cannot be written"
             : !c.busyWith.empty()      ? c.busyWith
             : !quiet                   ? "waiting for a quiet moment"
             : c.now < notBefore_       ? "trying again in a minute"
             : !c.saved && !texturesDue_ ? "waiting for the project to be saved"
                                        : "starting");
    } else {
        waiting_.clear();
    }
    if (c.project.empty() || !c.writable || !quiet || c.now < notBefore_) {
        return;
    }
    if (assetsDue_) {
        // Here, not on the thread: the tools that write the list run on this one.
        assetsDue_ = false;
        if (const auto r = settleAssetList(c.project); !r) {
            log::warn("clean-up: {}", r.error().message);
        }
    }
    if (texturesDue_) {
        start(c, std::nullopt);
        return;
    }
    if (due_ && c.saved && hooks_.openState) {
        std::optional<OpenState> state = hooks_.openState();
        if (!state) {
            notBefore_ = c.now + kRetrySeconds;
            return;
        }
        start(c, std::move(state));
    }
}

void ProjectCleaner::note(std::string_view reason) {
    if (waiting_ != reason) {
        waiting_ = reason;
        log::info("clean-up is due: {}", reason);
    }
}

void ProjectCleaner::start(const Conditions& c, std::optional<OpenState> state) {
    startedAt_ = c.state;
    work_ = std::make_unique<Work>();
    work_->project = c.project;
    work_->textures = !state.has_value();
    work_->links = std::move(links_);
    work_->thread = std::jthread([w = work_.get(), project = c.project, level = c.level, state = std::move(state), hooks = hooks_] {
        // Another copy may be reading or writing the same project, or an older one its texture folder.
        std::function<bool()> used = hooks.usedElsewhere ? hooks.usedElsewhere(project) : std::function<bool()>{};
        const auto stop = [&] {
            if (!w->stop && used && used()) {
                w->problem = "another copy of AV Gen uses this project";
                used = {};
                w->stop = true;
            }
            return w->stop.load();
        };
        try {
            if (stop()) {
                // Later.
            } else if (!state) {
                if (const auto facts = scanProject(project, {}, stop)) {
                    w->paused = pausedWords(*facts);
                }
                if (const auto r = assets::retireProjectTextureCache(project, hooks.textures, stop); !r && !w->stop) {
                    w->problem = r.error().message;
                }
                (void)assets::trimTextureCache(hooks.textures, assets::kTextureCacheMost, stop);
                w->finished = w->problem.empty() && !stop();
            } else {
                const auto run = [&]() -> Result<RunReport> {
                    auto facts = scanProject(project, state->texts(), stop);
                    if (!facts) {
                        return std::unexpected(facts.error());
                    }
                    w->paused = pausedWords(*facts);
                    const auto plan = planProject(project, *facts, level, w->links, stop);
                    if (!plan) {
                        return std::unexpected(plan.error());
                    }
                    if (facts->rounds.empty()) {
                        return RunReport{}; // only questions so far
                    }
                    if (!plan->refused.empty()) {
                        return fail("{}", plan->refused);
                    }
                    if (const auto noted = noteLeavingAssets(project, *plan); !noted) {
                        return std::unexpected(noted.error());
                    }
                    RunHooks files = hooks.files;
                    files.stop = stop;
                    return runCleanup(project, *plan, files);
                };
                if (auto r = run()) {
                    w->finished = !r->stopped;
                    w->report = std::move(*r);
                } else if (!w->stop) {
                    w->problem = r.error().message;
                }
            }
        } catch (const std::exception& e) {
            w->problem = e.what();
        }
        w->done = true;
    });
}

void ProjectCleaner::collect(const Conditions& c) {
    work_->thread.join();
    const std::unique_ptr<Work> w = std::move(work_);
    if (w->project != project_) {
        return; // another project is open now
    }
    if (w->paused && !loose_) {
        paused_ = *w->paused;
    }
    if (w->textures) {
        texturesDue_ = texturesDue_ && !w->finished;
    } else {
        links_ = std::move(w->links);
        assetsDue_ = true;
        if (w->report) {
            for (const Skipped& s : w->report->skipped) {
                log::info("clean-up left {}: {}", s.path, s.why);
            }
            if (w->finished && w->report->removed.empty()) {
                log::info("clean-up: nothing to remove");
            }
            if (!w->report->removed.empty()) {
                ++removals_;
                log::info("clean-up: removed {} old files ({:.2f} GB), kept {} small copies{}", w->report->removed.size(),
                          static_cast<double>(w->report->bytes) / 1e9, w->report->smallCopies, w->finished ? "" : "; it was stopped and goes on later");
            }
            report_ = std::move(w->report);
        }
        due_ = due_ && !w->finished;
    }
    if (!w->problem.empty()) {
        log::info("clean-up: {}", w->problem);
    }
    notBefore_ = w->finished || w->problem.empty() ? 0.0 : c.now + kRetrySeconds;
}

} // namespace avgen::app::cleanup
