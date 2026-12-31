#pragma once

// ADR-3391: a look picker. A project names slots -- which of several shader layers shows, which value a parameter has,
// where in a range a number stands -- and a look is one choice for every slot. On a trigger the picker draws several
// looks and takes the one least like what was shown lately; a look among the last `noRepeat` is refused outright, not
// made unlikely.
//
// JSON (a project's top-level "lookPickers", an array):
//   { "name": "main", "seed": 7, "candidates": 12, "noRepeat": 24,
//     "transition": 4.0, "minHold": 8.0, "startOn": "now" | "beat" | "bar",
//     "triggers": [ { "signal": "beat.phrasePulse", "threshold": 0.5 } ], "every": 0.0, "everyBars": 0,
//     "energy": { "signal": "audio.energy", "bias": 0.6 }, "hold": false, "keepMemory": true,
//     "slots": [
//       { "name": "world", "kind": "layers", "weight": 2.0, "locked": false,
//         "options": [ { "layer": "tunnel", "weight": 1.0, "family": "dark", "energy": 0.8 }, { "name": "none" } ] },
//       { "name": "colours", "kind": "values", "parameter": "palette/select", "blend": false,
//         "options": [ { "name": "gold", "value": 0 }, { "name": "ice", "value": 1 } ] },
//       { "name": "twist", "kind": "range", "parameter": "shader/tunnel/twist", "min": 0.0, "max": 1.0, "steps": 8 } ],
//     "start": { "world": "tunnel", "colours": "gold", "twist": 0.2 },
//     "favourites": [ { "name": "opening", "look": { "world": "tunnel" } } ] }
//
// This file is the data, the choosing and the state machine, with no engine in it. What each frame's time and signals
// are, and what a seek or a take does, is app/look_pickers (ADR-3392).

#include "core/error.hpp"
#include "signals/signal_bus.hpp"

#include <nlohmann/json_fwd.hpp>

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::params {

inline constexpr std::size_t kMaxLookPickers = 8;
inline constexpr std::size_t kMaxLookSlots = 24;
inline constexpr std::size_t kMaxLookOptions = 128;
inline constexpr std::size_t kMaxLookFavourites = 64;
inline constexpr std::size_t kMaxLookMemory = 256;
inline constexpr std::size_t kMaxLookName = 40; // a slot's, a picker's or an option's: a take writes all three on one line

enum class LookSlotKind : std::uint8_t { Layers, Values, Range };
enum class LookStart : std::uint8_t { Now, Beat, Bar };
[[nodiscard]] const char* lookSlotKindName(LookSlotKind kind);
[[nodiscard]] const char* lookStartName(LookStart start);

struct LookOption {
    std::string name;         // unique in its slot; a layer's own name when none is given
    std::string layer;        // kind Layers: the shader layer; empty shows none
    std::vector<float> value; // kind Values: one number per component of the parameter
    float weight = 1.0f;      // how often it is drawn; 0 = only by hand
    std::string family;       // options of one family are half alike
    std::optional<float> energy; // 0..1
};

struct LookSlot {
    std::string name;
    LookSlotKind kind = LookSlotKind::Layers;
    std::string parameter;  // Values, Range
    bool blend = false;     // Values: the numbers are blended over the transition instead of cut
    bool locked = false;
    float weight = 1.0f;    // how much of the difference between two looks this slot is
    std::vector<LookOption> options;
    float min = 0.0f;       // Range
    float max = 1.0f;
    int steps = 8;          // Range: two numbers in one step of the range count as the same
    bool whole = false;     // Range: whole numbers only
    // How many different choices it has: options that can be drawn, or steps.
    [[nodiscard]] std::size_t choices() const;
    [[nodiscard]] int optionNamed(std::string_view name) const; // -1: none
};

struct LookTrigger {
    std::string signal;
    float threshold = 0.5f;
};

// One slot's part of a look: an option, or the number of a range. Neither: the look says nothing of that slot.
struct LookValue {
    int option = -1;
    std::optional<float> number;
    [[nodiscard]] bool empty() const { return option < 0 && !number; }
    bool operator==(const LookValue&) const = default;
};
using Look = std::vector<LookValue>; // one per slot

struct LookFavourite {
    std::string name;
    Look look;
};

struct LookPickerSpec {
    std::string name;
    std::uint64_t seed = 1;
    int candidates = 12;
    int noRepeat = 24;
    float transition = 4.0f;
    float minHold = 8.0f;
    LookStart startOn = LookStart::Now;
    std::vector<LookTrigger> triggers;
    float every = 0.0f;  // seconds, 0 = no timer
    int everyBars = 0;   // bars, 0 = none
    std::string energySignal;
    float energyBias = 0.5f;
    bool hold = false;
    bool keepMemory = true;
    std::vector<LookSlot> slots;
    Look start;          // empty: the first look is picked too
    std::vector<LookFavourite> favourites;

    [[nodiscard]] nlohmann::json toJson() const;
    static Result<LookPickerSpec> fromJson(const nlohmann::json& j);
    [[nodiscard]] int slotNamed(std::string_view name) const;
    [[nodiscard]] std::string freeFavouriteName() const; // "Look 3"
    // A look by names, which is how a project, a take and the kept memory write one: {"world": "tunnel", "twist": 0.2}.
    [[nodiscard]] nlohmann::json lookToJson(const Look& look) const;
    // Slots and options that are not there (any more) are left out of the look; `unknown` gets their names.
    [[nodiscard]] Look lookFromJson(const nlohmann::json& j, std::vector<std::string>* unknown = nullptr) const;
};
[[nodiscard]] nlohmann::json lookPickersToJson(const std::vector<LookPickerSpec>& pickers);
[[nodiscard]] Result<std::vector<LookPickerSpec>> lookPickersFromJson(const nlohmann::json& j);

// The looks shown, oldest first, and how many were ever picked (the random numbers are a function of the seed and that
// count, so two shows with the same seed do not make the same evening).
struct LookMemory {
    std::vector<Look> looks;
    std::uint64_t picks = 0;
    void add(const Look& look);
    [[nodiscard]] nlohmann::json toJson(const LookPickerSpec& spec) const;
    static LookMemory fromJson(const LookPickerSpec& spec, const nlohmann::json& j);
};

// 0 the same, 1 nothing alike. `skip` (one per slot, may be empty) leaves slots out.
[[nodiscard]] float lookDistance(const LookPickerSpec& spec, const Look& a, const Look& b, const std::vector<bool>& skip = {});
// Whether two looks are the same look: every option the same and every number in the same step.
[[nodiscard]] bool sameLook(const LookPickerSpec& spec, const Look& a, const Look& b);

struct LookChoice {
    Look look;
    int refused = 0;        // drawn looks thrown away because they were among the last `noRepeat`
    bool searched = false;  // every drawn one was, so the unused looks were gone through instead
    bool allUsed = false;   // no unused look exists: one not seen for longest was taken
};
// The next look after `current`. Nothing when the slots leave only one look. `locked` holds a slot at its place in
// `current`; `energy` is the signal's level now.
[[nodiscard]] std::optional<LookChoice> chooseLook(const LookPickerSpec& spec, const LookMemory& memory, const Look& current,
                                                   const std::vector<bool>& locked, std::optional<float> energy);

// What a picker shows: per slot the share of every option (kind Layers, they add up to 1) or the parameter's numbers.
using LookMix = std::vector<std::vector<float>>;
[[nodiscard]] LookMix mixOf(const LookPickerSpec& spec, const Look& look);
// From `from` to `look`, `progress` 0..1 of the way (already eased). A slot the look says nothing of stays at `from`.
[[nodiscard]] LookMix blendMix(const LookPickerSpec& spec, const LookMix& from, const Look& look, float progress);
[[nodiscard]] float easeLook(double sinceStart, float transition);

// The opacities that show `shares` of layers drawn one over the other. `order` is each option's place in the drawing
// order and `background` whether it is a background layer (the others are effects over the picture, which mix by their
// share). With these a crossfade between background layers keeps its brightness at every moment, whichever is on top
// and however many are part way.
[[nodiscard]] std::vector<float> layerOpacities(const std::vector<float>& shares, const std::vector<int>& order,
                                                const std::vector<bool>& background);

// A look coming in: from `at`, over `transition` seconds.
struct LookChange {
    double at = 0.0;
    float transition = 0.0f;
    Look look;
};

// What one step of a picker hears.
struct LookInputs {
    double time = 0.0;
    double dt = 0.0;
    bool triggered = false;     // a trigger signal crossed its threshold in this step
    bool beat = false;
    bool bar = false;
    std::optional<float> energy;
    bool hold = false;
    std::vector<bool> locked;   // one per slot
    float transition = 0.0f;
    float minHold = 0.0f;
    bool next = false;          // a person's: hold and minHold do not stop it
    std::optional<Look> go;     // a person's, a favourite
};

// The picker's state machine: a pure function of its start and the steps it is given.
class LookSequence {
public:
    // Begins at `start` (or, when it is empty, at a look chosen with `memory`), at `time`.
    void begin(const LookPickerSpec& spec, LookMemory memory, const Look& start, double time);
    [[nodiscard]] std::optional<LookChange> step(const LookPickerSpec& spec, const LookInputs& in);
    // Takes a look as shown without choosing it (a recorded one).
    void show(const LookPickerSpec& spec, const Look& look, double time);
    void forget(); // the memory, but for the look that shows

    [[nodiscard]] const Look& current() const { return current_; }
    [[nodiscard]] const LookMemory& memory() const { return memory_; }
    [[nodiscard]] std::uint64_t refused() const { return refused_; }
    [[nodiscard]] double lastChange() const { return lastChange_; }
    [[nodiscard]] bool waiting() const { return pendingSince_.has_value(); }
    void setLastChange(double time) { lastChange_ = time; }

private:
    LookMemory memory_;
    Look current_;
    double lastChange_ = 0.0;
    int bars_ = 0;                       // since the last change
    std::optional<double> pendingSince_; // a change waiting for its beat or bar
    std::optional<Look> pendingLook_;    // that one, when it is a favourite
    bool byHand_ = false;                // that one is a person's
    std::optional<float> energy_;        // smoothed
    std::uint64_t refused_ = 0;
};

// The trigger signals' edges and the bar line, read from a bus. A continuous signal fires when it rises through its
// threshold, an event when it fires at that strength.
class LookEars {
public:
    // `heard` says which triggers count (one per trigger; empty: all).
    void listen(const LookPickerSpec& spec, const signals::SignalBus& bus, LookInputs& in, const std::vector<bool>& heard = {});
    void reset() { *this = LookEars{}; }

private:
    std::vector<std::optional<signals::SignalId>> ids_;
    std::optional<signals::SignalId> energy_, beat_, bar_;
    std::size_t busSize_ = 0;
    std::vector<std::optional<float>> last_;
    std::optional<float> lastBar_;
};

} // namespace avgen::params
