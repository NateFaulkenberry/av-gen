#pragma once

// ADR-3392: the project's look pickers as the engine runs them -- what each frame's looks are, in a song, in front of a
// live input and in a take. The choosing itself is params/look_picker (ADR-3391).
//
//   song      The looks are a function of song time: the pickers are run once over the song on their own 60 Hz grid,
//             from the signals a seek's replay rebuilds and the timeline, and every frame reads that record. So a play, a
//             scrub and a render show the same looks at any frame rate. The record grows as far as it is asked for.
//   free      With a live input there is no song time to be a function of: the picker steps with the frames, hears the
//             whole bus, and carries on from the memory kept from earlier shows.
//   taken over  A song plays and a person asks for something (Next, a favourite, hold, a lock), or a signal fires that
//             only exists live: it runs free from the look that shows, until the playhead is moved.
//   recorded  A take plays back: the looks are the recorded ones and nothing is chosen.
//
// The parameters (none is saved: the "lookPickers" block is what the project says, these are the performer's hands):
//   picker/<name>/next, hold, favourite (1.. the favourites in order, 0 none), transition, minHold, lock/<slot>

#include "params/look_picker.hpp"
#include "params/parameter_set.hpp"
#include "params/timeline.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace avgen::shaders {
class ShaderLayerSet;
}

namespace avgen::app {

// The song's signals, rebuilt from its start: step k is the instant k / kLookRate.
inline constexpr double kLookRate = 60.0;
class LookSongSignals {
public:
    virtual ~LookSongSignals() = default;
    virtual void restart(bool withSources) = 0;
    [[nodiscard]] virtual const signals::SignalBus& step(std::uint64_t k) = 0;
    [[nodiscard]] virtual double beats() const = 0; // the musical position of the last step
    // Whether the rebuilt bus carries it.
    [[nodiscard]] virtual bool rebuilds(std::string_view signal) const = 0;
};

struct LookFrame {
    double seconds = 0.0; // song time
    double dt = 0.0;
    bool song = true;     // no live input: the looks are the song's
    bool take = false;    // a take or a rehearsal: no memory of earlier shows, and none left behind
    bool step = true;     // false: this instant is only looked at
    std::uint64_t songKey = 0;
    const signals::SignalBus* bus = nullptr;
    LookSongSignals* signals = nullptr;
    const params::Timeline* timeline = nullptr;
};

struct LookPickerStatus {
    std::string name;
    params::Look look;
    float transition = 0.0f;       // of the change that brought it
    float progress = 1.0f;         // how far it has come in
    std::uint64_t serial = 0;      // counts the changes shown
    bool hold = false;
    std::vector<bool> locked;
    bool waiting = false;          // a change is waiting for its beat or bar
    bool song = false;             // the looks are the song's
    std::size_t remembered = 0;
    std::uint64_t refused = 0;     // drawn looks thrown away because they were shown lately
};

class LookPickers {
public:
    [[nodiscard]] bool empty() const { return pickers_.empty(); }
    [[nodiscard]] std::vector<params::LookPickerSpec> specs() const;
    [[nodiscard]] const params::LookPickerSpec* spec(std::string_view name) const;
    // Replaces the pickers. One that stays (by name) keeps its hands, its memory and the look that shows where its slots
    // still have them.
    void set(std::vector<params::LookPickerSpec> specs, params::ParameterSet& params);
    void attach(params::ParameterSet& params);
    void detach();                             // the parameter set is about to be cleared
    void unregister(params::ParameterSet& params);

    // Once a frame, after the timeline and before the routes.
    void update(const LookFrame& frame);
    // Writes what the pickers show at the last update onto the finals.
    // (Only the parameters under `prefix`, when there is one.)
    void apply(params::ParameterSet& params, const shaders::ShaderLayerSet& layers, std::string_view prefix = {}) const;
    // The playhead was moved: a song's looks are the song's again.
    void seeked();
    // The song's looks as far as `seconds`, then `apply` for that instant (a seek's replay of what reads them).
    void showSongAt(const LookFrame& frame);
    [[nodiscard]] bool writes(std::string_view prefix) const; // whether a slot drives a parameter under it
    [[nodiscard]] bool listensTo(std::string_view signal) const;

    // A person's wishes. False when there is no such picker (or slot, or favourite).
    bool next(std::string_view name);
    bool go(std::string_view name, const params::Look& look);
    bool setHold(std::string_view name, bool on);
    bool setLocked(std::string_view name, std::string_view slot, bool on);
    bool forget(std::string_view name);
    // Keeps the look that shows among the favourites, as "Look 1", "Look 2", ... The project has changed when it says true.
    bool saveFavourite(std::string_view name);

    // A take's looks (src/take): while `on`, a picker shows what `showRecorded` last gave it.
    void setRecorded(bool on);
    void showRecorded(std::string_view name, const params::Look& look, float transition);
    // The changes still coming in at the last update, by picker, and one of them taken up again after `showRecorded`
    // (false when the picker's slots are no longer what it was written for).
    [[nodiscard]] nlohmann::json fadesUnderWay() const;
    bool resumeRecorded(std::string_view name, const nlohmann::json& fade);

    [[nodiscard]] std::vector<LookPickerStatus> status() const;
    // The looks shown live, by picker; what an earlier show left. `keptSerial` moves when there is more to keep.
    [[nodiscard]] nlohmann::json keptMemory() const;
    void setKeptMemory(const nlohmann::json& kept);
    [[nodiscard]] std::uint64_t keptSerial() const { return keptSerial_; }
    // Signals a trigger or the energy names that a song's record cannot hear (they only exist live), as found so far.
    [[nodiscard]] std::vector<std::string> liveOnly(std::string_view name) const;

private:
    struct Shown {
        params::LookChange change;
        params::LookMix from;
        std::uint64_t picks = 0;
    };
    struct Song {
        params::LookSequence sequence;
        params::LookEars ears;
        std::vector<Shown> shown; // the first is the look it begins with
        std::vector<bool> heard;  // per trigger: rebuilt, so the record listens to it
        std::optional<float> lastNext;
        std::optional<float> lastFavourite;
    };
    struct Free {
        bool running = false;
        bool takenOver = false;
        bool take = false;
        params::LookSequence sequence;
        params::LookEars ears;
        Shown shown;
        double clock = 0.0;
    };
    struct Picker {
        params::LookPickerSpec spec;
        std::uint64_t specKey = 0;
        // null while detached
        params::Parameter<float>* next = nullptr;
        params::Parameter<bool>* hold = nullptr;
        params::Parameter<int>* favourite = nullptr;
        params::Parameter<float>* transition = nullptr;
        params::Parameter<float>* minHold = nullptr;
        std::vector<params::Parameter<bool>*> locks;
        // the hands, kept while the parameters are away
        bool holds = false;
        std::vector<bool> locked;
        float seconds = 0.0f; // transition
        float least = 0.0f;   // minHold
        std::optional<float> lastNext;
        std::optional<float> lastFavourite;
        bool wantsNext = false;
        std::optional<params::Look> wants;

        Song song;
        Free free;
        params::LookMemory kept;
        std::optional<params::Look> carried; // the look to begin with, when it runs free next
        params::LookMix mix;
        params::Look look;
        float transitionNow = 0.0f;
        float progress = 1.0f;
        params::LookMix from; // of a change still coming in; else empty
        double since = 0.0;   // and how long ago it began
        std::uint64_t serial = 0;
        double shownAt = -1.0;
        bool showsSong = false;
    };

    [[nodiscard]] Picker* find(std::string_view name);
    [[nodiscard]] const Picker* find(std::string_view name) const;
    void readHands(Picker& p) const;
    void keep(Picker& p); // what it showed live, before it stops running free
    void present(Picker& p, const Shown& shown, double now, bool song);
    void extend(const LookFrame& frame);
    void restartSong(const LookFrame& frame);
    [[nodiscard]] static const Shown& shownAt(const Song& song, double seconds);
    void takeOver(Picker& p, double seconds);
    void stepFree(Picker& p, const LookFrame& frame, bool asks, const std::optional<params::Look>& go, bool liveTrigger);
    [[nodiscard]] float songValue(const params::IParameter* param, float base, const params::TimelineClock& clock) const;

    std::vector<Picker> pickers_;
    std::vector<params::Track> songTracks_; // the timeline's on the pickers' parameters
    std::uint64_t songKey_ = 0;
    std::uint64_t songSteps_ = 0;
    bool songStarted_ = false;
    bool recorded_ = false;
    std::uint64_t keptSerial_ = 0;
    mutable std::set<std::string> missing_; // said once
};

// What the pickers of each project have shown, in AV Gen's settings folder: a show leaves the project as it was saved.
class LookMemoryStore {
public:
    explicit LookMemoryStore(std::filesystem::path folder) : folder_(std::move(folder)) {}
    [[nodiscard]] nlohmann::json get(const std::filesystem::path& project);
    void put(const std::filesystem::path& project, nlohmann::json memory);
    [[nodiscard]] bool unwritten() const { return !unwritten_.empty(); }
    [[nodiscard]] Result<void> write(); // not while a show runs
    [[nodiscard]] std::filesystem::path fileFor(const std::filesystem::path& project) const;

private:
    std::filesystem::path folder_;
    std::map<std::filesystem::path, nlohmann::json> memories_; // by file
    std::map<std::filesystem::path, std::filesystem::path> unwritten_; // file -> project
};

} // namespace avgen::app
