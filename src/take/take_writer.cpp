#include "take/take_writer.hpp"

#include "core/project_folder.hpp"

#include <algorithm>

#if defined(__unix__) || defined(__APPLE__)
#include <sys/file.h>
#include <unistd.h>
#endif

namespace avgen::take {

TakeWriter::TakeWriter(TakeWriterOptions options) : options_(std::move(options)) {}

Result<std::unique_ptr<TakeWriter>> TakeWriter::create(TakeWriterOptions options) {
    if (!validTakeName(options.name)) {
        return fail("a take's name uses letters, numbers, spaces, - and _, up to 64 characters");
    }
    if ((options.channels == 0) != (options.sampleRate == 0)) {
        return fail("a take's audio needs both a sample rate and channels");
    }
    std::unique_ptr<TakeWriter> writer(new TakeWriter(std::move(options)));
    if (auto r = writer->begin(); !r) {
        return std::unexpected(r.error());
    }
    return writer;
}

Result<void> TakeWriter::begin() {
    if (auto there = projectFolderThere(options_.takesDir.parent_path()); !there) {
        stopped_ = true;
        return there;
    }
    std::error_code ec;
    std::filesystem::create_directories(options_.takesDir, ec);
    dir_ = options_.takesDir / options_.name;
    if (!std::filesystem::create_directory(dir_, ec) || ec) {
        stopped_ = true; // the folder is not ours: the destructor writes nothing into it
        return fail("a take called '{}' is already there, or the folder cannot be made", options_.name);
    }
    header_.name = options_.name;
    header_.startHostNs = options_.startHostNs;
    header_.sampleRate = options_.sampleRate;
    header_.channels = options_.channels;
    header_.setup = options_.setup;

    events_.reset(std::fopen((dir_ / kEventsFile).string().c_str(), "wb"));
    if (!events_) {
        stopped_ = true;
        return fail("cannot create the take's event log");
    }
#if defined(__unix__) || defined(__APPLE__)
    // Held while recording: recovery will not touch a take another copy of the app is still writing.
    ::flock(::fileno(events_.get()), LOCK_EX | LOCK_NB);
#endif
    if (header_.hasAudio()) {
        if (auto r = wav_.open(dir_ / kAudioFile, header_.sampleRate, header_.channels); !r) {
            stopped_ = true;
            return r;
        }
        const auto samples = static_cast<std::size_t>(std::max(options_.bufferSeconds, 0.01) *
                                                      static_cast<double>(header_.sampleRate)) *
                             header_.channels;
        ring_ = std::make_unique<SpscRingBuffer>(samples);
        scratch_.assign(kScratchFrames * header_.channels, 0.0f);
        out_.assign(kScratchFrames * header_.channels, 0.0f);
    }
    if (auto r = writeHeader(dir_, header_); !r) {
        stopped_ = true;
        return r;
    }
    lastFlush_ = std::chrono::steady_clock::now();
    if (options_.startThread) {
        thread_ = std::jthread([this](std::stop_token token) {
            while (!token.stop_requested()) {
                service();
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        });
    }
    return {};
}

TakeWriter::~TakeWriter() {
    if (thread_.joinable()) {
        thread_.request_stop();
        thread_.join();
    }
    // Destroyed without `stop` (the app is going down): what is queued is written and the take is left unfinished,
    // for recovery to find.
    if (!stopped_) {
        service();
        flushFiles();
    }
}

// Room for a whole block, or none of it: a lost block is remembered and becomes a gap before the next one.
bool TakeWriter::reserve(std::uint32_t channelCount, std::uint32_t frames) noexcept {
    if (!ring_ || failed() || frames == 0) {
        return false;
    }
    const std::size_t samples = static_cast<std::size_t>(frames) * header_.channels;
    const bool fits = channelCount == header_.channels && ring_->freeSpace() >= samples;
    if (fits && lostFrames_ != 0 && gaps_.push(Gap{ringFrames_, lostFrames_})) {
        lostFrames_ = 0;
    }
    if (!fits || lostFrames_ != 0) {
        lostFrames_ += frames;
        droppedFrames_.fetch_add(frames, std::memory_order_relaxed);
        return false;
    }
    ringFrames_ += frames;
    return true;
}

void TakeWriter::audioInterleaved(const float* samples, std::uint32_t channelCount, std::uint32_t frames) noexcept {
    if (samples == nullptr || !reserve(channelCount, frames)) {
        return;
    }
    ring_->write(std::span<const float>(samples, static_cast<std::size_t>(frames) * channelCount));
}

void TakeWriter::audioPlanar(const float* const* channels, std::uint32_t channelCount,
                             std::uint32_t frames) noexcept {
    if (channels == nullptr || !reserve(channelCount, frames)) {
        return;
    }
    for (std::uint32_t done = 0; done < frames;) {
        const std::uint32_t chunk = std::min<std::uint32_t>(frames - done, kScratchFrames);
        for (std::uint32_t f = 0; f < chunk; ++f) {
            for (std::uint32_t c = 0; c < channelCount; ++c) {
                scratch_[static_cast<std::size_t>(f) * channelCount + c] = channels[c][done + f];
            }
        }
        ring_->write(std::span<const float>(scratch_.data(), static_cast<std::size_t>(chunk) * channelCount));
        done += chunk;
    }
}

void TakeWriter::audioGap(std::uint64_t frames) noexcept {
    if (!ring_ || failed() || frames == 0) {
        return;
    }
    lostFrames_ += frames;
    droppedFrames_.fetch_add(frames, std::memory_order_relaxed);
}

bool TakeWriter::event(const TakeEvent& e) noexcept {
    // A device's name may be cut; its id may not (no separator left means the cut fell inside the id).
    if (e.truncated && (e.kind == TakeEventKind::Osc || e.kind == TakeEventKind::Set || e.kind == TakeEventKind::Look ||
                        (e.kind == TakeEventKind::Device && e.textView().find('\x1f') == std::string_view::npos))) {
        refusedAddresses_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (!failed() && queue_.push(e)) {
        return true;
    }
    droppedEvents_.fetch_add(1, std::memory_order_relaxed);
    return false;
}

void TakeWriter::service() {
    if (failed()) {
        return;
    }
    if (options_.allowWrite && !options_.allowWrite()) {
        fail_("the disk is full or the take cannot be written; recording stopped");
        return;
    }
    drainEvents();
    drainAudio();
    const auto now = std::chrono::steady_clock::now();
    if (std::chrono::duration<double>(now - lastFlush_).count() >= options_.flushSeconds) {
        flushFiles();
        lastFlush_ = now;
    }
}

bool TakeWriter::writeLine(const TakeEvent& e) {
    std::string line = eventToLine(e);
    line.push_back('\n');
    if (std::fwrite(line.data(), 1, line.size(), events_.get()) != line.size()) {
        fail_("the take's event log cannot be written; recording stopped");
        return false;
    }
    ++lines_;
    return true;
}

void TakeWriter::drainEvents() {
    TakeEvent e;
    // Bounded, so a flood cannot keep the writer from the audio.
    for (std::size_t i = 0; i < kEventCapacity && !failed() && queue_.pop(e); ++i) {
        writeLine(e);
    }
}

void TakeWriter::drainAudio() {
    if (!ring_) {
        return;
    }
    const std::uint32_t channels = header_.channels;
    while (!failed()) {
        // The samples first, then the gaps: a gap is queued before the samples that follow it.
        const std::size_t ready = ring_->available() / channels;
        if (!haveGap_) {
            haveGap_ = gaps_.pop(nextGap_);
        }
        if (haveGap_ && nextGap_.at <= consumedFrames_) {
            TakeEvent gap;
            gap.kind = TakeEventKind::Gap;
            gap.sample = wav_.frames();
            gap.frames = nextGap_.frames;
            haveGap_ = false;
            if (!wav_.appendSilence(gap.frames)) {
                fail_("the take's audio cannot be written; recording stopped");
                return;
            }
            writeLine(gap);
            continue;
        }
        std::size_t n = std::min(ready, kScratchFrames);
        if (haveGap_) {
            n = static_cast<std::size_t>(std::min<std::uint64_t>(n, nextGap_.at - consumedFrames_));
        }
        if (n == 0) {
            break;
        }
        ring_->read(std::span<float>(out_.data(), n * channels));
        consumedFrames_ += n;
        if (!wav_.append(std::span<const float>(out_.data(), n * channels))) {
            fail_("the take's audio cannot be written; recording stopped");
            return;
        }
    }
    framesWritten_.store(wav_.frames(), std::memory_order_relaxed);
}

void TakeWriter::flushFiles() {
    if (failed() || !events_) {
        return;
    }
    bool ok = std::fflush(events_.get()) == 0;
#if defined(__unix__) || defined(__APPLE__)
    ok = ::fsync(::fileno(events_.get())) == 0 && ok;
#endif
    if (ring_) {
        ok = wav_.flush() && ok;
    }
    // Losses go into the header as they happen, so a take recovered after a crash still says what it is missing.
    const std::uint64_t losses = droppedFrames() + droppedEvents() + refusedAddresses();
    if (ok && losses != reportedLosses_) {
        header_.droppedFrames = droppedFrames();
        header_.droppedEvents = droppedEvents();
        header_.refusedAddresses = refusedAddresses();
        ok = writeHeader(dir_, header_).has_value();
        reportedLosses_ = losses;
    }
    if (!ok) {
        fail_("the take cannot be put on disk; recording stopped");
    }
}

void TakeWriter::fail_(const char* what) {
    {
        const std::lock_guard lock(problemMutex_);
        problem_ = what;
    }
    failed_.store(true, std::memory_order_release);
}

std::string TakeWriter::problem() const {
    const std::lock_guard lock(problemMutex_);
    return problem_;
}

Result<void> TakeWriter::stop(std::uint64_t endHostNs) {
    if (stopped_) {
        return fail("this take has already stopped");
    }
    if (thread_.joinable()) {
        thread_.request_stop();
        thread_.join();
    }
    stopped_ = true;
    service();
    if (!failed() && ring_) {
        // Input lost after the last block that fitted: the capture has stopped, so it is safe to take here.
        if (const std::uint64_t lost = lostFrames_; lost != 0) {
            TakeEvent gap;
            gap.kind = TakeEventKind::Gap;
            gap.sample = wav_.frames();
            gap.frames = lost;
            lostFrames_ = 0;
            if (wav_.appendSilence(lost)) {
                writeLine(gap);
                framesWritten_.store(wav_.frames(), std::memory_order_relaxed);
            } else {
                fail_("the take's audio cannot be written");
            }
        }
    }
    flushFiles();
    header_.endHostNs = endHostNs;
    header_.frames = ring_ ? wav_.frames() : 0;
    header_.events = lines_;
    header_.droppedFrames = droppedFrames();
    header_.droppedEvents = droppedEvents();
    header_.refusedAddresses = refusedAddresses();
    header_.clippedSamples = wav_.clipped();
    header_.state = failed() ? "failed" : "complete";
    header_.problem = problem();
    wav_.close();
    events_.reset(); // releases the lock
    auto written = writeHeader(dir_, header_);
    if (failed()) {
        return fail("{}", header_.problem);
    }
    return written;
}

} // namespace avgen::take
