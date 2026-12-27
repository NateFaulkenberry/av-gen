#pragma once

// Scene states and world macros (ADR-031). Both are thin layers over existing mechanisms:
//   * a State = a preset name + transition settings + triggers; a transition is a preset morph
//     (params::applyPresetBlend, the same operation timeline cues use) driven by the engine
//     clock with an easing curve and optional beat/bar quantisation;
//   * a WorldMacro = a macro knob ("macros/<knob>", signal "macro.<knob>") plus a target map;
//     applying it writes ordinary ModRoutes (source "macro.<knob>", remap min..max, curve) into
//     the modulator, so every other layer (timeline, OSC, presets, offline) sees plain routes.
// Nothing here evaluates parameters itself.

#include "core/error.hpp"
#include "params/modulation.hpp"
#include "params/parameter_set.hpp"
#include "params/preset.hpp"
#include "params/processor.hpp"
#include "params/run_writes.hpp"
#include "signals/signal_bus.hpp"

#include <nlohmann/json_fwd.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::app {

enum class TransitionEasing : std::uint8_t { Linear, Smooth, EaseIn, EaseOut, EaseInOut, Bezier };
[[nodiscard]] const char* transitionEasingName(TransitionEasing easing);
[[nodiscard]] std::optional<TransitionEasing> transitionEasingFromName(std::string_view name);
enum class TransitionQuantize : std::uint8_t { None, Beat, Bar };
[[nodiscard]] const char* transitionQuantizeName(TransitionQuantize q);
[[nodiscard]] std::optional<TransitionQuantize> transitionQuantizeFromName(std::string_view name);
// Eased progress in [0, 1]; Bezier uses (c0, c1) as the y of the inner control points.
[[nodiscard]] float easeTransition(TransitionEasing easing, float t, float c0 = 0.42f, float c1 = 0.58f);

struct StateTransition {
    double seconds = 2.0;
    TransitionEasing easing = TransitionEasing::Smooth;
    float bezierC0 = 0.42f;
    float bezierC1 = 0.58f;
    TransitionQuantize quantize = TransitionQuantize::None; // start on the next beat/bar
};

// When a trigger fires the machine goes to the state that owns it (`target` overrides).
enum class TriggerKind : std::uint8_t {
    Manual,   // only go()/OSC
    Beat,     // every `every`-th beat.pulse event
    Bar,      // every `every`-th bar (beat.bar phase wrap)
    Onset,    // audio.onset events with audio.onsetStrength >= threshold
    Signal,   // `signal` rises through `threshold`
    Macro,    // "macro.<signal>" rises through `threshold` (falls when `falling`)
    Phrase,   // every `every`-th musical phrase (ADR-041)
    Section,  // every `every`-th section
    Cue,      // reserved: cues address states through their preset
    // ADR-1164, appended: the current (committed) state has lasted `threshold` seconds. With `from`, a state's own
    // length; with a bar-quantised target transition, it lands on the bar.
    Elapsed,
};
[[nodiscard]] const char* triggerKindName(TriggerKind kind);
[[nodiscard]] std::optional<TriggerKind> triggerKindFromName(std::string_view name);

struct StateTrigger {
    TriggerKind kind = TriggerKind::Manual;
    std::string signal;          // Signal / Macro (knob name)
    float threshold = 0.5f;
    bool falling = false;        // Signal/Macro: fire on the falling crossing instead
    // ADR-1164: Signal/Macro fire every frame the condition HOLDS (value >= threshold, or < when `falling`), not only
    // on the crossing. With `from`, a ladder cannot stick: a state whose exit is already exceeded when it is entered
    // (after a jump, or a transition that masked the signal) still leaves.
    bool hold = false;
    // ADR-1164: fire only while the machine is idle -- no transition running or waiting for its beat. A periodic
    // trigger (a camera move on every phrase) then never interrupts a morph another trigger started.
    bool idle = false;
    int every = 1;               // Beat / Bar
    std::string fromState;       // only when the current state has this name ("" = any)
    std::string target;          // state to go to ("" = the owning state)
    bool enabled = true;
};

struct SceneState {
    std::string name;
    std::string preset;          // preset in the project's bank
    StateTransition transition;
    std::vector<StateTrigger> triggers;
};

struct BeatInfo {
    bool beatPulse = false;
    bool phrasePulse = false;   // a phrase boundary passed this frame
    float sectionPhase = 0.0f;  // 0..1 through the current section, for section edges
    float barPhase = 0.0f;
    bool onset = false;
    float onsetStrength = 0.0f;
    double beatSeconds = 0.5;    // seconds per beat (for quantised starts)
    double barSeconds = 2.0;
};

class StateMachine {
public:
    std::vector<SceneState> states;
    std::string initial;         // applied instantly on reset() when set

    [[nodiscard]] const SceneState* find(std::string_view name) const;
    [[nodiscard]] SceneState* find(std::string_view name);
    // Starts a transition to `name` (from the current parameter bases). Returns false when the
    // state or its preset is unknown. `instant` skips the transition.
    // This is somebody picking a state: with `writes` (ADR-3276), what it writes is theirs, and a save records it. What
    // `update` and `reset` recall by themselves is the piece playing, and is recorded in `writes` as that.
    bool go(std::string_view name, params::ParameterSet& params, const params::PresetBank& presets, bool instant = false,
            params::RunWrites* writes = nullptr);
    // Evaluates triggers against the bus, then advances the running transition (writes bases).
    void update(double seconds, double dt, const signals::SignalBus& bus, const BeatInfo& beat,
                params::ParameterSet& params, const params::PresetBank& presets, params::RunWrites* writes = nullptr);
    // Back to the initial state, with the machine's own clock restarted at `seconds` (0 = the start of the piece).
    // The clock matters: the initial state is entered at `seconds`, and every `elapsed` trigger measures from there.
    // Leaving it at the last second updated (it once was) meant a second ADR-1168 replay re-entered the initial state
    // "at" the previous target and then replayed from zero, so no elapsed trigger could fire before that target.
    void reset(params::ParameterSet& params, const params::PresetBank& presets, double seconds = 0.0,
               params::RunWrites* writes = nullptr);

    [[nodiscard]] const std::string& current() const { return current_; }
    [[nodiscard]] const std::string& pending() const { return pending_; }
    [[nodiscard]] float progress() const { return progress_; }
    // Whether the running (or last) transition is one the piece made by itself, not one somebody picked.
    [[nodiscard]] bool writesByRun() const { return pendingByRun_; }
    [[nodiscard]] bool transitioning() const { return !pending_.empty(); }
    [[nodiscard]] int currentIndex() const;
    [[nodiscard]] bool empty() const { return states.empty(); }

    [[nodiscard]] nlohmann::json toJson() const;
    Result<void> fromJson(const nlohmann::json& j);
    [[nodiscard]] Result<void> validate(const params::PresetBank& presets) const;

private:
    std::string current_;
    std::string pending_;
    params::Preset from_;
    // ADR-1168: the running transition's blend, resolved once: each named parameter, its start and target values.
    // Rebuilt when the transition or the parameter set's size changes (a reload re-registers everything).
    struct BlendItem {
        params::IParameter* param = nullptr;
        std::vector<float> from;
        std::vector<float> to;
        std::shared_ptr<params::RunWrite> write; // when the piece recalled the state
    };
    std::vector<BlendItem> blend_;
    std::string blendFor_;
    std::size_t blendParams_ = 0;
    std::uint64_t blendRemovals_ = 0;
    const params::ParameterSet* blendSet_ = nullptr;
    double startSeconds_ = 0.0;
    double enteredSeconds_ = 0.0; // ADR-1164: when `current_` was last committed (Elapsed triggers)
    double waitUntil_ = -1.0;    // quantised start (< 0 = none)
    float progress_ = 1.0f;
    // trigger edge state
    int beatCounter_ = 0;
    int barCounter_ = 0;
    int phraseCounter_ = 0;
    int sectionCounter_ = 0;
    float lastBarPhase_ = 0.0f;
    float lastSectionPhase_ = 0.0f;
    std::vector<float> lastSignal_; // per (state, trigger) flattened
    std::string pendingQuantized_;  // go() waiting for the next beat/bar
    bool pendingByRun_ = false;     // who asked for the running transition, and for the waiting one
    bool quantizedByRun_ = false;
    double lastSeconds_ = 0.0;
    bool start(std::string_view name, params::ParameterSet& params, const params::PresetBank& presets, bool instant,
               bool byRun, params::RunWrites* writes);
    void beginTransition(const SceneState& state, params::ParameterSet& params, const params::PresetBank& presets,
                         double seconds, bool instant, bool byRun, params::RunWrites* writes);
};

// ---- world macros ----------------------------------------------------------------------------

struct WorldMacroTarget {
    std::string path;            // parameter path
    int component = -1;
    float min = 0.0f;            // knob 0 -> min, knob 1 -> max (after the curve)
    float max = 1.0f;
    params::CurveType curve = params::CurveType::Linear;
    float curveAmount = 1.0f;
    params::ModOp op = params::ModOp::Add; // Add offsets the base; Replace sets it
};

struct WorldMacro {
    std::string name;            // knob name ("macros/<name>", signal "macro.<name>")
    std::string label;           // UI label ("WORLD ENERGY")
    float defaultValue = 0.5f;
    std::vector<WorldMacroTarget> targets;
    [[nodiscard]] nlohmann::json toJson() const;
    static Result<WorldMacro> fromJson(const nlohmann::json& j);
    // The routes this macro expands to (source "macro.<name>", remap min..max, curve, op).
    [[nodiscard]] std::vector<params::ModRoute> routes() const;
    [[nodiscard]] static bool isGenerated(const params::ModRoute& route, std::string_view macroName);
};
// Removes the routes previously generated for `macro` from `modulator` and adds the current ones.
void applyWorldMacro(const WorldMacro& macro, params::Modulator& modulator);
void removeWorldMacroRoutes(std::string_view macroName, params::Modulator& modulator);

} // namespace avgen::app
