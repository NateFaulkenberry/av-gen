#pragma once

// What the Edit workspace's own bottom tabs (Audio, Timeline) need from the frame (ADR-2427; plan Phase E, E-7 and E-8).
// All Session-side; the host callbacks are Studio's own (the file dialog, the transport's position, the playhead seek).

#include "ui/edit/field_edit.hpp"
#include "ui/session/read_cache.hpp"
#include "ui/session/session_client.hpp"
#include "ui/studio/store.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>

namespace avgen::ui::workspace {

// The scene's contact sounds as Studio plays them (ADR-3241).
struct ContactSoundFacts {
    enum class Track : std::uint8_t { None, Making, Ready, Failed };
    bool ruled = false; // a rule plays a sound
    bool on = true;
    double level = 0.0; // dB
    Track track = Track::None;
};

struct TabEnv {
    session::SessionClient* client = nullptr;
    studio::StudioStore* store = nullptr;
    session::ReadCache* cache = nullptr;
    std::function<void(double)> seek;                                            // sequencer.set_playhead (coalesced)
    std::function<double()> playhead;                                            // Studio's transport position
    std::function<void(std::function<void(std::string)>)> pickAudioFile;        // the native file dialog
    std::function<void()> openAdvanced;
    // The Stems tab: what is heard from a stem now (0..1, smoothed; nothing while stopped or unread), and selecting a
    // stem so the inspector shows its details.
    std::function<std::optional<double>(const std::string& key, double gainDb)> stemMeter;
    // ADR-3445: something is sounding (the transport plays or a live input is open). Unset: taken as yes.
    std::function<bool()> soundRunning;
    std::function<void(const std::string& key)> selectStem;
    std::function<ContactSoundFacts()> contactSounds;
    std::function<std::string()> focusedRow;                                     // the inspector's first parameter row
    // G-9: cut the film again with the director's saved settings (Camera > Enable Auto-director), and whether it can.
    std::function<void()> recut;
    std::function<session::Gate()> recutGate;
};

// A read parsed once per answer: the cache hands back the same address when it refetches in place, so the parse is
// redone when the answer is new or the revisions moved while it was fresh.
template <class T>
class Parsed {
public:
    template <class Parse>
    const T& get(const session::ReadCache::Read& read, const session::RevisionKey& key, Parse&& parse) {
        if (read.value == nullptr) {
            return value_;
        }
        if (read.value != from_ || read.serial != serial_ || (read.fresh && key_ != key) || !parsed_) {
            from_ = read.value;
            serial_ = read.serial;
            key_ = read.fresh ? std::optional<session::RevisionKey>(key) : std::nullopt;
            value_ = parse(*read.value);
            parsed_ = true;
        }
        return value_;
    }
    void reset() {
        from_ = nullptr;
        key_.reset();
        value_ = T{};
        parsed_ = false;
    }
    [[nodiscard]] bool has() const { return parsed_; }

private:
    const nlohmann::json* from_ = nullptr;
    std::uint64_t serial_ = 0;
    std::optional<session::RevisionKey> key_;
    T value_{};
    bool parsed_ = false;
};

// A one-line message that fades after a few seconds.
struct LineNote {
    std::string text;
    bool good = false;
    std::chrono::steady_clock::time_point at{};
    void set(std::string t, bool ok, std::chrono::steady_clock::time_point now) {
        text = std::move(t);
        good = ok;
        at = now;
    }
    [[nodiscard]] const std::string* live(std::chrono::steady_clock::time_point now) const {
        return text.empty() || now - at > std::chrono::seconds{8} ? nullptr : &text;
    }
};

} // namespace avgen::ui::workspace
