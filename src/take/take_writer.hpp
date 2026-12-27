#pragma once

// Records a take (ADR-3335). Three threads touch it, and none of the two that matter to a show ever waits:
//
//   capture thread  audioInterleaved / audioPlanar / audioGap -> a lock-free ring; no allocation, lock or file call
//   engine thread   event                                     -> a lock-free queue; no allocation, lock or file call
//   writer thread   drains both into audio.wav and events.log and puts them on disk about once a second
//
// Input the writer could not keep up with becomes silence of the same length, so the audio stays on the sample clock,
// and is counted. A failed write (a full disk) stops the recording and says so; it never reaches back to the callers.
//
// This class records what it is given. It opens no device.

#include "core/ring_buffer.hpp"
#include "core/spsc_queue.hpp"
#include "take/take_format.hpp"
#include "take/wav_file.hpp"

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace avgen::take {

struct TakeWriterOptions {
    std::filesystem::path takesDir; // `<project>/takes`
    std::string name;
    std::uint64_t startHostNs = 0;
    std::uint32_t sampleRate = 0;   // 0 with channels 0: a take with no audio
    std::uint32_t channels = 0;
    nlohmann::json setup = nlohmann::json::object();
    double flushSeconds = 1.0;
    double bufferSeconds = 4.0;     // how far the disk may fall behind before input is lost
    // Test seams. `allowWrite` false stands for a full disk; without a thread the caller runs `service`.
    std::function<bool()> allowWrite;
    bool startThread = true;
};

class TakeWriter {
public:
    static constexpr std::size_t kEventCapacity = 8192;

    // Creates `<takesDir>/<name>/`. Refuses a name already taken: a take is never overwritten.
    [[nodiscard]] static Result<std::unique_ptr<TakeWriter>> create(TakeWriterOptions options);
    ~TakeWriter();
    TakeWriter(const TakeWriter&) = delete;
    TakeWriter& operator=(const TakeWriter&) = delete;

    // ---- the capture thread ----
    void audioInterleaved(const float* samples, std::uint32_t channelCount, std::uint32_t frames) noexcept;
    void audioPlanar(const float* const* channels, std::uint32_t channelCount, std::uint32_t frames) noexcept;
    void audioGap(std::uint64_t frames) noexcept; // input the device produced and nobody received

    // ---- the engine thread ----
    bool event(const TakeEvent& e) noexcept; // false: dropped or refused (and counted)

    // ---- the writer's own work (its thread, or the caller's with startThread false) ----
    void service();

    // Ends the take. The callers above must have stopped. Writes what is left and marks the take complete.
    [[nodiscard]] Result<void> stop(std::uint64_t endHostNs);

    [[nodiscard]] const std::filesystem::path& directory() const { return dir_; }
    [[nodiscard]] bool failed() const { return failed_.load(std::memory_order_acquire); }
    [[nodiscard]] std::string problem() const;
    // Any thread: for the recording indicator.
    [[nodiscard]] std::uint64_t framesWritten() const { return framesWritten_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t droppedFrames() const { return droppedFrames_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t refusedAddresses() const { return refusedAddresses_.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t droppedEvents() const { return droppedEvents_.load(std::memory_order_relaxed); }

private:
    struct Gap {
        std::uint64_t at = 0;     // the ring frame it comes before
        std::uint64_t frames = 0;
    };
    static constexpr std::size_t kScratchFrames = 512;

    explicit TakeWriter(TakeWriterOptions options);
    [[nodiscard]] Result<void> begin();
    [[nodiscard]] bool reserve(std::uint32_t channelCount, std::uint32_t frames) noexcept;
    void drainAudio();
    void drainEvents();
    bool writeLine(const TakeEvent& e);
    void flushFiles();
    void fail_(const char* what);

    TakeWriterOptions options_;
    std::filesystem::path dir_;
    TakeHeader header_;
    WavWriter wav_;
    FilePtr events_;
    std::unique_ptr<SpscRingBuffer> ring_;
    SpscQueue<Gap, 64> gaps_;
    SpscQueue<TakeEvent, kEventCapacity> queue_;

    // capture thread only (and `stop`, after it has stopped)
    std::vector<float> scratch_;
    std::uint64_t ringFrames_ = 0;
    std::uint64_t lostFrames_ = 0;
    // writer thread only
    std::vector<float> out_;
    std::uint64_t consumedFrames_ = 0;
    Gap nextGap_{};
    bool haveGap_ = false;
    std::uint64_t lines_ = 0;
    std::uint64_t reportedLosses_ = 0; // what the header on disk already says
    std::chrono::steady_clock::time_point lastFlush_{};

    std::atomic<std::uint64_t> framesWritten_{0};
    std::atomic<std::uint64_t> droppedFrames_{0};
    std::atomic<std::uint64_t> droppedEvents_{0};
    std::atomic<std::uint64_t> refusedAddresses_{0};
    std::atomic<bool> failed_{false};
    mutable std::mutex problemMutex_;
    std::string problem_;
    bool stopped_ = false;
    std::jthread thread_;
};

} // namespace avgen::take
