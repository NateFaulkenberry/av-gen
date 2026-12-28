#include "app/take_control.hpp"

#include "app/engine.hpp"
#include "sonic/live.hpp"

#include <fmt/chrono.h>
#include <fmt/format.h>

#include <algorithm>
#include <system_error>

namespace avgen::app {

namespace fs = std::filesystem;

std::string takeTimeText(double seconds) {
    const auto s = static_cast<long long>(std::max(0.0, seconds));
    if (s >= 3600) {
        return fmt::format("{}:{:02}:{:02}", s / 3600, s / 60 % 60, s % 60);
    }
    return fmt::format("{}:{:02}", s / 60, s % 60);
}

TakeControl::TakeControl(Engine& engine, TakeControlOptions options) : engine_(engine), options_(std::move(options)) {}

TakeControl::~TakeControl() { stop(); }

fs::path TakeControl::takesDir() const { return engine_.projectPath().parent_path() / "takes"; }

std::uint64_t TakeControl::now() const { return options_.now ? options_.now() : sonic::hostNowNs(); }

std::uint64_t TakeControl::freeNow() const {
    // The takes folder may not be there yet: its parent is on the same disk.
    const fs::path where = engine_.projectPath().parent_path();
    if (options_.freeBytes) {
        return options_.freeBytes(where);
    }
    std::error_code ec;
    const fs::space_info space = fs::space(where, ec);
    return ec ? ~0ull : space.available; // a disk that will not say is not a full one
}

std::string TakeControl::refusal() const {
    if (engine_.projectPath().empty()) {
        return "Save the project first";
    }
    if (engine_.takeRun() != nullptr) {
        return "A take is playing";
    }
    if (recorder_ == nullptr && freeNow() < kTakeBytesToStart) {
        return "The disk is nearly full";
    }
    return {};
}

std::string TakeControl::nextName(const fs::path& dir) const {
    const std::time_t at = options_.wallClock ? options_.wallClock() : std::time(nullptr);
    std::tm local{};
    localtime_r(&at, &local);
    const std::string base = fmt::format("Take {:%Y-%m-%d %H%M}", local);
    std::string name = base;
    std::error_code ec;
    for (int n = 2; fs::exists(dir / name, ec); ++n) {
        name = fmt::format("{} {}", base, n);
    }
    return name;
}

Result<void> TakeControl::start() {
    if (recorder_ != nullptr) {
        return fail("a take is already being recorded");
    }
    if (const std::string why = refusal(); !why.empty()) {
        return fail("{}", why);
    }
    TakeRecorderOptions options;
    options.takesDir = takesDir();
    options.name = nextName(options.takesDir);
    options.countInSeconds = options_.countInSeconds;
    options.startThread = options_.startThread;
    if (options_.now) {
        options.now = options_.now;
    }
    auto made = TakeRecorder::start(engine_, std::move(options));
    if (!made) {
        return std::unexpected(made.error());
    }
    recorder_ = std::move(*made);
    directory_ = recorder_->directory();
    notice_.clear();
    bytes_ = 0;
    measure();
    return {};
}

void TakeControl::stop(const std::string& why) {
    if (recorder_ == nullptr) {
        return;
    }
    const double length = recorder_->seconds();
    const std::string name = directory_.filename().string();
    const auto stopped = recorder_->stop();
    recorder_.reset();
    const std::string saved = fmt::format("Saved {} ({})", name, takeTimeText(length));
    if (!stopped) {
        notice_ = fmt::format("Recording stopped: {}. {} has what was written before that", stopped.error().message, name);
    } else {
        notice_ = why.empty() ? saved : fmt::format("{}. {}", why, saved);
    }
}

void TakeControl::measure() {
    measuredNs_ = now();
    free_ = freeNow();
    bytes_ = recorder_->audioBytes();
}

void TakeControl::service() {
    if (recorder_ == nullptr) {
        return;
    }
    if (recorder_->failed()) {
        stop(); // says what failed
        return;
    }
    if (now() - measuredNs_ >= 1'000'000'000ull) {
        measure();
        if (free_ < kTakeBytesToRun) {
            stop("Recording stopped: the disk is nearly full");
        }
    }
}

double TakeControl::seconds() const { return recorder_ != nullptr ? recorder_->seconds() : 0.0; }

double TakeControl::countIn() const {
    return recorder_ != nullptr ? std::max(0.0, options_.countInSeconds - recorder_->seconds()) : 0.0;
}

} // namespace avgen::app
