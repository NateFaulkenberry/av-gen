#include "app/live_profile_hook.hpp"

#include "app/directing_evaluate.hpp"
#include "app/directing_record.hpp"
#include "app/engine.hpp"
#include "app/interactive_resolution.hpp"
#include "app/profile_pause.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <fstream>
#include <mutex>
#include <optional>
#include <sstream>
#include <thread>

namespace avgen::app {

namespace fs = std::filesystem;

std::vector<std::string> liveProfileCommand(const fs::path& executable, const fs::path& project, const fs::path& json,
                                            const ai::ProfileRequest& r) {
    std::vector<std::string> argv{executable.string(), "--live-profile", "--project", project.string(),
                                  "--mode", r.mode, "--target-fps", fmt::format("{}", r.targetFps),
                                  "--size", fmt::format("{}x{}", r.width, r.height),
                                  "--start", fmt::format("{}", r.start), "--quality", r.quality,
                                  "--json", json.string(), "--no-text"};
    if (r.deep) {
        argv.push_back("--deep");
    }
    if (r.verifyCandidates > 0) {
        argv.push_back("--verify-candidates");
        argv.push_back(std::to_string(r.verifyCandidates));
    }
    if (!r.compare.empty()) {
        argv.insert(argv.end(), {"--compare", r.compare});
    }
    if (r.optimize) {
        argv.insert(argv.end(), {"--optimize", "--hero-policy", r.heroPolicy, "--optimize-risk", r.maxRisk});
    }
    if (r.critic && (r.optimize || !r.compare.empty())) {
        argv.push_back("--ab-critic");
    }
    return argv;
}

namespace {

class ProfileHandle final : public ai::DeferredResult {
public:
    explicit ProfileHandle(std::shared_ptr<ProfilePause> pause) : pause_(std::move(pause)) {}
    ~ProfileHandle() override {
        cancel_ = true;
        if (thread_.joinable()) {
            thread_.join();
        }
        std::error_code ec;
        fs::remove(copy_, ec);
        fs::remove(json_, ec);
        fs::remove(progress_, ec);
    }
    Result<void> start(Engine& live, const ai::ProfileRequest& request, const fs::path& executable,
                       const fs::path& scratchDir) {
        apply_ = request.apply;
        std::error_code ec;
        fs::create_directories(scratchDir, ec);
        auto copy = writeRecordingCopy(live, scratchDir);
        if (!copy) {
            return std::unexpected(copy.error());
        }
        copy_ = *copy;
        json_ = copy_;
        json_.replace_extension(".liveprofile.json");
        std::vector<std::string> argv = liveProfileCommand(executable, copy_, json_, request);
        progress_ = json_;
        progress_ += ".progress";
        std::uint64_t drawnBefore = 0;
        if (pause_) {
            if (request.optimize) { // minutes long: Studio draws one picture between the measured runs
                argv.insert(argv.end(), {"--progress-file", progress_.string()});
            }
            drawnBefore = pause_->drawn();
            pause_->began(progress_);
        }
        thread_ = std::thread([this, argv, dir = scratchDir, drawnBefore] {
            {
                std::lock_guard lock(mutex_);
                phase_ = "profiling";
            }
            auto outcome = runProcess(argv, dir, &cancel_, 1800.0);
            std::lock_guard lock(mutex_);
            if (!outcome) {
                error_ = outcome.error().message;
            } else if (outcome->cancelled) {
                error_ = "cancelled";
            } else if (outcome->exitCode != 0) {
                error_ = fmt::format("the profiler exited {}: {}", outcome->exitCode,
                                     outcome->err.size() > 2000 ? outcome->err.substr(outcome->err.size() - 2000)
                                                                : outcome->err);
            } else {
                std::ifstream in(json_);
                std::stringstream text;
                text << in.rdbuf();
                result_ = nlohmann::json::parse(text.str(), nullptr, false);
                if (result_.is_discarded()) {
                    error_ = "the profiler wrote no readable record";
                }
            }
            if (pause_) {
                shared_ = pause_->drawn() != drawnBefore;
                pause_->ended(progress_, shared_);
            }
            done_ = true;
        });
        return {};
    }
    [[nodiscard]] bool done() const override { return done_.load(); }
    [[nodiscard]] std::string phase() const override {
        std::lock_guard lock(mutex_);
        return phase_;
    }
    [[nodiscard]] Result<nlohmann::json> take() override {
        if (thread_.joinable()) {
            thread_.join();
        }
        std::lock_guard lock(mutex_);
        if (!error_.empty()) {
            return fail("{}", error_);
        }
        nlohmann::json out = result_;
        out["summary"] = fmt::format("{} ({} candidate(s))", result_.value("status", std::string("?")),
                                     result_.contains("candidates") ? result_["candidates"].size() : 0);
        if (shared_) {
            out["contended"] = "Studio was drawing at the same time, so slow frames may come from sharing the GPU.";
        }
        const std::vector<std::string> levers = leversToApply(out);
        if (apply_ != ai::ProfileRequest::Apply::None) {
            out["applying"] = levers;
            out["applyingBasis"] = apply_ == ai::ProfileRequest::Apply::Chosen
                                       ? "the search's chosen combination (MEASURED to reach the target)"
                                       : "the measured low-risk set (low risk, hero-safe, a saving outside the noise)";
        }
        return out;
    }
    // ADR-1113: main thread, once -- the levers become project ceilings (ADR-1101), never scene edits.
    void settle(Engine& engine, const nlohmann::json& value) override {
        const std::vector<std::string> levers = leversToApply(value);
        if (levers.empty()) {
            return;
        }
        LiveProjectSettings s = engine.liveSettings();
        LiveQualityRung c = s.overrides.value_or(LiveQualityRung{});
        for (const auto& l : levers) {
            (void)applyLeverToCeiling(c, l);
        }
        s.overrides = c;
        engine.setLiveSettings(s);
    }
    void cancel() override { cancel_ = true; }

private:
    [[nodiscard]] std::vector<std::string> leversToApply(const nlohmann::json& record) const {
        if (apply_ == ai::ProfileRequest::Apply::None || !record.contains("optimization")) {
            return {};
        }
        const nlohmann::json& o = record["optimization"];
        if (apply_ == ai::ProfileRequest::Apply::Chosen) {
            return o.value("reached", false) ? o.value("chosen", std::vector<std::string>{}) : std::vector<std::string>{};
        }
        return o.value("lowRisk", std::vector<std::string>{});
    }
    ai::ProfileRequest::Apply apply_ = ai::ProfileRequest::Apply::None;
    std::thread thread_;
    std::atomic<bool> cancel_{false};
    std::atomic<bool> done_{false};
    mutable std::mutex mutex_;
    std::string phase_ = "starting";
    std::string error_;
    nlohmann::json result_;
    fs::path copy_, json_, progress_;
    std::shared_ptr<ProfilePause> pause_;
    bool shared_ = true; // until a pause says otherwise
};

} // namespace

ai::ProfileHook makeProfileHook(fs::path executable, fs::path scratchDir, std::shared_ptr<ProfilePause> pause) {
    return [executable = std::move(executable), scratchDir = std::move(scratchDir), pause = std::move(pause)](
               Engine& engine, const ai::ProfileRequest& request) -> Result<std::shared_ptr<ai::DeferredResult>> {
        auto handle = std::make_shared<ProfileHandle>(pause);
        if (auto r = handle->start(engine, request, executable, scratchDir); !r) {
            return std::unexpected(r.error());
        }
        return handle;
    };
}

} // namespace avgen::app
