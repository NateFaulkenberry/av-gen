#pragma once

// ADR-3397: colours that follow the chord being played. A wheel has one colour per pitch class; the root, third and fifth
// of the chord held pick three of them, and those are written into the look: lights, materials, fog, a shader layer's
// colour input, a role of the project palette.
//
// JSON (a project's top-level "harmony"):
//   { "source": "notes",
//     "wheels": [ { "name": "Night", "colors": [ [r, g, b] x 12 ] }, { "builtIn": "fifths" } ],
//     "wheel": 0, "wheelTransition": 2.0,        which wheel, and how long a change of it takes (seconds)
//     "transition": 0.8, "hold": 0.5,            how long a change of chord takes, and the least time between two
//     "lock": false,                             stay on the colours there are
//     "idle": "keep" | "rest", "idleAfter": 4.0, "rest": [ [r, g, b] x 3 ],
//     "bindings": [ { "color": "root" | "third" | "fifth", "target": "shader/scope/tint",
//                     "component": -1, "gain": 1.0, "mode": "replace" | "multiply" } ] }
// Colours are linear RGB, as every colour parameter is; "#rrggbb" is read as sRGB. Colour 0 is C, 1 C#, ... 11 B.
//
// Parameters: harmony/wheel, /wheelTransition, /transition, /hold, /lock and /idleAfter are the person's. harmony/root,
// /third and /fifth are the colours now; they are written every frame and never saved.
//
// Frame order: `publish` before the routes (last frame's chord and colours, as signals), `step` and `apply` after them, as
// the palette's. A binding to "palette/role/<name>" replaces that role's colour before the palette writes its targets.
//
// Everything is a function of the notes at each step and the state before it, so a song's notes replayed from
// zero on the same frames give the same colours.

#include "core/error.hpp"
#include "params/palette.hpp"
#include "params/parameter_set.hpp"
#include "signals/signal_bus.hpp"
#include "sonic/chord.hpp"

#include <glm/glm.hpp>
#include <nlohmann/json_fwd.hpp>

#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::params {

struct HarmonyWheel {
    std::string name;
    std::string builtIn; // the id of the built-in wheel it is; empty: `colors` are its own
    std::array<glm::vec3, 12> colors{};
};

// The wheels that come with the engine, computed, not stored: the hues are evenly spaced in OKLCh.
struct BuiltInWheel {
    const char* id;
    const char* name;
    const char* about;
};
[[nodiscard]] std::span<const BuiltInWheel> builtInWheels();
[[nodiscard]] std::optional<HarmonyWheel> builtInWheel(std::string_view id);

enum class HarmonyColor : std::uint8_t { Root, Third, Fifth };
inline constexpr std::array<const char*, 3> kHarmonyColorNames{"root", "third", "fifth"};

struct HarmonyBinding {
    HarmonyColor color = HarmonyColor::Root;
    std::string target;
    int component = -1;
    float gain = 1.0f;
    PaletteMode mode = PaletteMode::Replace;
};

struct HarmonyState {
    sonic::Chord chord;                 // the one the colours show; root -1 before any
    int wheel = -1;                     // -1: take the parameter's without a blend
    std::array<glm::vec3, 3> from{};    // OKLab
    std::array<glm::vec3, 3> to{};
    double start = 0.0;                 // of the blend, on `clock`
    float duration = 0.0f;
    bool resting = false;
    bool changed = false;               // the last step took up another chord
    // What is being listened to, on `clock`: seconds of steps.
    double clock = 0.0;
    unsigned held = 0;
    sonic::Chord heard;
    double heardSince = 0.0;
    bool heardAdded = false;            // a note was added to make it, not let go
    bool heardFresh = false;            // it began after a silence
    bool heardTaken = false;
    sonic::Chord waiting;               // heard for long enough, until `hold` allows it; root -1 none
    double lastChange = -1.0e9;
    double lastHeld = -1.0e9;
};

class HarmonyPalette {
public:
    std::string source = "notes";
    std::vector<HarmonyWheel> wheels;
    int wheel = 0; // the parameters' defaults
    float wheelTransition = 2.0f;
    float transition = 0.8f;
    float hold = 0.5f;
    bool lock = false;
    bool rests = false;
    float idleAfter = 4.0f;
    std::array<glm::vec3, 3> rest{};
    std::vector<HarmonyBinding> bindings;

    // How long notes must stand before they are a chord: two or more, one alone, and what is left when others are let go.
    // A run of notes shorter than kAloneSeconds changes nothing.
    static constexpr double kChordSeconds = 0.04;
    static constexpr double kAloneSeconds = 0.12;
    static constexpr double kReleaseSeconds = 0.25;

    [[nodiscard]] bool empty() const { return wheels.empty(); }
    [[nodiscard]] nlohmann::json toJson() const;
    static Result<HarmonyPalette> fromJson(const nlohmann::json& j);

    void attach(ParameterSet& params);
    void detach(ParameterSet& params);
    void forgetParameters(); // the set they were in is gone

    // The value of a control parameter for a step: nullptr reads the finals. A replay passes the bases, or a timeline's.
    using ReadControl = std::function<float(const Parameter<float>&)>;
    // `dt`: the seconds since the last step, 0 for the first and after a jump.
    void step(double dt, const sonic::HeldNotes& held, const ReadControl& read = nullptr);
    void reset() { state_ = HarmonyState{}; }
    // An edited block goes on from what is played: the same chord, on the wheels there are now, at once.
    void continueFrom(const HarmonyState& state);
    [[nodiscard]] const HarmonyState& state() const { return state_; }

    // The colour now, linear.
    [[nodiscard]] glm::vec3 color(HarmonyColor which) const;
    [[nodiscard]] int wheelNow() const { return std::max(state_.wheel, 0); }

    // The roles of the project palette this drives, for Palette::roleColors.
    [[nodiscard]] std::map<std::string, glm::vec3> roleColors() const;
    // Writes harmony/root, /third, /fifth and every other binding's target.
    void apply(ParameterSet& params);
    // Every parameter whose colour is the harmony's: the bindings', those of the palette roles it drives, and its own.
    [[nodiscard]] std::vector<std::string> targets(const Palette& palette) const;
    [[nodiscard]] const std::vector<std::string>& unresolved() const { return unresolved_; }

    // chord.root, chord.minor, chord.confidence, chord.change and harmony.<color>.<r|g|b>.
    static void declare(signals::SignalBus& bus);
    void publish(signals::SignalBus& bus) const;

private:
    void listen(const sonic::HeldNotes& held, double holdSeconds, float blendSeconds);
    void blend(const std::array<glm::vec3, 3>& to, float seconds);
    [[nodiscard]] std::array<glm::vec3, 3> colorsOf(const sonic::Chord& chord) const; // on the wheel now, OKLab
    [[nodiscard]] glm::vec3 labNow(std::size_t i) const;

    Parameter<float>* wheelParam_ = nullptr;
    Parameter<float>* wheelTransitionParam_ = nullptr;
    Parameter<float>* transitionParam_ = nullptr;
    Parameter<float>* holdParam_ = nullptr;
    Parameter<float>* lockParam_ = nullptr;
    Parameter<float>* idleAfterParam_ = nullptr;
    std::array<Parameter<glm::vec3>*, 3> out_{};
    HarmonyState state_;
    std::vector<std::string> unresolved_;
};

inline constexpr std::string_view kPaletteRoleTarget = "palette/role/";

} // namespace avgen::params
