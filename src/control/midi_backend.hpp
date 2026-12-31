#pragma once

// Internal seam between the platform-independent MIDI code (parser, inbox, public classes in
// midi_common.cpp) and the per-platform backends (midi_coremidi.cpp, midi_stub.cpp). Not part
// of the public interface; include only from src/control/midi_*.cpp.

#include "control/midi.hpp"

#include <cstddef>
#include <cstdint>
#include <array>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <vector>

namespace avgen::control::detail {

// Test hook. While a guard is set it is asked before a device input or a virtual source is opened, and a
// non-empty answer refuses the open with that text. inject() opens nothing and is not asked. Process-wide.
using MidiOpenGuard = std::string (*)(const std::string& what);
void setMidiOpenGuard(MidiOpenGuard guard);

// ADR-1701: the bounded queue every transport (device backend, inject) feeds, and the device table.
// Producers may run on any thread (CoreMIDI's receive thread, tests); the consumer drains from the
// engine thread. The ring is allocated once (setQueueLimit) and a push never allocates: a message is
// plain data and the critical section is a copy.
//
// Full policy. Continuous messages (CC, pitch bend, pressure) stop entering the ring at 3/4 of its
// capacity and go to a small table keyed by device, channel, kind and number instead, where the
// latest value replaces the previous one: a stalled consumer then still receives every control's
// final position, not a backlog of obsolete ones. Everything else (notes, program, transport, device
// removals) may use the whole ring. A note that finds the ring full is dropped and counted, and the
// next drain ends with a DeviceRemoved for kAllMidiDevices so the consumer releases every gate rather
// than leave one held by a lost note-off.
class MidiInbox {
public:
    static constexpr std::size_t kDefaultQueueLimit = 4096;
    static constexpr std::size_t kOverflowSlots = 64;

    MidiInbox();
    void push(std::span<const MidiMessage> messages);
    std::size_t drain(std::vector<MidiMessage>& out);
    [[nodiscard]] MidiInput::Stats stats() const;
    void setQueueLimit(std::size_t limit);
    void clear();

    // The device table. `connectDevice` returns the slot for `id` (an earlier slot of a device that
    // reconnects, else a new one) and marks it connected; `disconnectDevice` marks it gone and queues
    // a DeviceRemoved for it, behind its last messages.
    std::uint16_t connectDevice(const std::string& id, const std::string& name, bool virtualSource);
    void disconnectDevice(std::uint16_t slot);
    [[nodiscard]] std::vector<MidiDeviceSlot> devices() const;
    [[nodiscard]] std::uint64_t deviceGeneration() const;

private:
    void pushLocked(const MidiMessage& m);
    struct Overflow {
        bool used = false;
        MidiMessage message;
    };

    mutable std::mutex mutex_;
    std::vector<MidiMessage> ring_;
    std::size_t head_ = 0;
    std::size_t size_ = 0;
    std::array<Overflow, kOverflowSlots> overflow_{};
    std::size_t overflowUsed_ = 0;
    bool notesLost_ = false;
    MidiInput::Stats stats_;
    mutable std::mutex devicesMutex_;
    std::vector<MidiDeviceSlot> devices_;
    std::uint64_t deviceGeneration_ = 0;
};

// Device side of MidiInput. Implementations deliver bytes to the inbox they were created with.
class MidiInputBackend {
public:
    virtual ~MidiInputBackend() = default;
    [[nodiscard]] virtual Result<void> open(const std::string& filter) = 0;
    virtual void close() = 0;
    [[nodiscard]] virtual bool isOpen() const = 0;
    [[nodiscard]] virtual std::vector<std::string> connectedSources() const = 0;
};

class MidiVirtualSourceBackend {
public:
    virtual ~MidiVirtualSourceBackend() = default;
    [[nodiscard]] virtual Result<void> open(const std::string& name) = 0;
    virtual void close() = 0;
    [[nodiscard]] virtual bool isOpen() const = 0;
    [[nodiscard]] virtual Result<void> send(std::span<const std::uint8_t> bytes) = 0;
};

// Implemented by exactly one backend translation unit per platform.
std::unique_ptr<MidiInputBackend> makeMidiInputBackend(MidiInbox& inbox);
std::unique_ptr<MidiVirtualSourceBackend> makeMidiVirtualSourceBackend();

// ADR-2890: when to try the system MIDI service again after creating the process-wide client failed. A
// failed attempt used to be final until restart. Attempts are spaced by a doubling wait (capped) and there are
// a bounded number of them, so a machine with no MIDI service costs a handful of cheap calls, not a loop.
// Pure: the caller supplies the clock, so a test can step it.
class MidiClientRetry {
public:
    static constexpr std::uint64_t kFirstWaitNs = 2'000'000'000ULL;
    static constexpr std::uint64_t kMaxWaitNs = 60'000'000'000ULL;
    static constexpr int kMaxAttempts = 12;

    // True when the client has not failed, or the wait since the last failure is over and attempts remain.
    [[nodiscard]] bool due(std::uint64_t nowNs) const {
        if (failures_ == 0) {
            return true;
        }
        return failures_ < kMaxAttempts && nowNs >= nextNs_;
    }
    void failed(std::uint64_t nowNs) {
        std::uint64_t wait = kFirstWaitNs;
        for (int i = 0; i < failures_ && wait < kMaxWaitNs; ++i) {
            wait *= 2;
        }
        wait = wait < kMaxWaitNs ? wait : kMaxWaitNs;
        ++failures_;
        nextNs_ = nowNs + wait;
    }
    void succeeded() { failures_ = 0; }
    [[nodiscard]] int failures() const { return failures_; }

private:
    int failures_ = 0;
    std::uint64_t nextNs_ = 0;
};

// ADR-3370: test hooks for the CoreMIDI backend (they do nothing without one). Process-wide: a test puts them back.
// While dropping, no setup notification (added, removed, setup changed) is acted on.
void midiDropSetupNotifications(bool drop);
// The next `attempts` connections of the source with exactly this name fail.
void midiFailConnects(const std::string& sourceName, int attempts);

// ADR-3370: what comparing the system's sources with the open inputs has cost, over every pass that had an input.
struct MidiReconcileStats {
    std::uint64_t passes = 0;
    std::uint64_t totalNs = 0;
    std::uint64_t maxNs = 0;
};
[[nodiscard]] MidiReconcileStats midiReconcileStats();

// Case-insensitive "name contains filter"; "" and "*" match everything.
[[nodiscard]] bool midiFilterMatches(const std::string& filter, const std::string& name);
[[nodiscard]] bool midiFilterIsWildcard(const std::string& filter);
// ADR-3419: whether an open input takes a source that appears after it opened: any it does not have yet and its
// filter matches, under a name filter as under "*".
[[nodiscard]] bool midiTakesLateSource(bool open, bool alreadyConnected, const std::string& filter,
                                       const std::string& name);

} // namespace avgen::control::detail
