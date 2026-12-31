#pragma once

// The performer controls, as logic (ADR-2407; Studio UI overhaul plan Phase F, piece F-7). ImGui-free.
//
// Seven knobs the performer rides during a show: gain, sensitivity, attack, release, smoothing, transients and sustain
// (G-5: the last two came from the retired Live panel's Response block). They are the same
// parameters the legacy Live panel writes (`audio/inputGain`, `sonic/response/sensitivity`, `.../attack`,
// `.../release`, and the live Sonic smoothing), and they are written the same way: DIRECTLY, never through the edit
// history. Plan decision O10: "performer controls are direct and not undone". A ride is a performance, not an edit; an
// undo stack that recorded every nudge would be useless and, mid-show, dangerous. So the panel labels them
// "live input: not undone" (`kNotUndoneLabel`), and nothing here ever opens a transaction, records a history entry or
// calls a Session tool. The project's revision still moves (the engine's authored-write rule, ADR-2154), exactly as it
// does for the legacy sliders.
//
// The values, their ranges and how a slider maps to them are in one table (`performerSpec`), so the view and the tests
// read the same numbers the legacy panel's sliders were built with. Reads and writes go through a `PerformerPort`; the
// engine-backed port is below, a fake one serves the tests.

#include "params/perform_controls.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace avgen::app {
class Engine;
}
namespace avgen::params {
class IParameter;
}

namespace avgen::ui::studio {

inline constexpr const char* kNotUndoneLabel = "live input: not undone";

enum class PerformerControl : std::uint8_t { Gain, Sensitivity, Attack, Release, Smoothing, Transients, Sustain };
inline constexpr std::size_t kPerformerControls = 7;

enum class PerformerScale : std::uint8_t {
    Linear,
    Log, // a multiplier: the slider is logarithmic
};

struct PerformerSpec {
    PerformerControl id = PerformerControl::Gain;
    const char* label = "";
    const char* path = "";  // the parameter; "" for smoothing (the live Sonic runtime's)
    const char* unit = "";  // "dB", "x", ""
    double lo = 0.0, hi = 1.0, def = 0.0; // in the control's own unit (gain in dB)
    PerformerScale scale = PerformerScale::Linear;
    const char* hint = "";
};

[[nodiscard]] const PerformerSpec& performerSpec(PerformerControl id);
[[nodiscard]] PerformerControl performerControlAt(std::size_t index);

// The unit-free slider position, 0..1, and back. Out-of-range values clamp.
[[nodiscard]] double performerNormalized(const PerformerSpec& spec, double value);
[[nodiscard]] double performerFromNormalized(const PerformerSpec& spec, double normalized);
[[nodiscard]] double performerClamp(const PerformerSpec& spec, double value);
// "+2.0 dB", "0.50", "1.00x".
[[nodiscard]] std::string performerText(const PerformerSpec& spec, double value);
// The gain parameter is linear; the control is in dB. Both ways, with the legacy panel's floor (1e-4) and ceiling (8).
[[nodiscard]] double gainDbToLinear(double db);
[[nodiscard]] double gainLinearToDb(double linear);

// What the controls read from and write to.
class PerformerPort {
public:
    virtual ~PerformerPort() = default;
    // The current value in the control's unit, or nullopt when this project does not have it (no sonic block: no
    // response controls).
    [[nodiscard]] virtual std::optional<double> read(PerformerControl id) const = 0;
    // Writes it directly. Returns whether it changed anything.
    virtual bool write(PerformerControl id, double value) = 0;
    // Back to the project's own value (the response controls) or neutral (gain 0 dB, smoothing 1x).
    virtual void reset(PerformerControl id) = 0;
    // ADR-3421: the controls the project lists, by parameter. They are ridden as the seven are.
    [[nodiscard]] virtual std::vector<params::PerformControl> projectControls() const { return {}; }
    [[nodiscard]] virtual std::optional<double> readProject(const std::string& /*parameter*/) const { return std::nullopt; }
    virtual bool writeProject(const std::string& /*parameter*/, double /*value*/) { return false; }
};

struct PerformerState {
    PerformerControl id = PerformerControl::Gain;
    bool available = false;
    double value = 0.0;
    double normalized = 0.0; // the slider's position
    std::string text;        // "+2.0 dB"
};

class PerformerControls {
public:
    explicit PerformerControls(PerformerPort& port) : port_(&port) {}

    [[nodiscard]] std::vector<PerformerState> read() const;
    // A slider moved: the value clamps to the range and is written directly. Returns whether it changed.
    bool set(PerformerControl id, double value);
    bool setNormalized(PerformerControl id, double normalized);
    void reset(PerformerControl id) { port_->reset(id); }
    void resetAll();

    // Every write the controls have made (a counter for the monitor and the tests: it is not an undo stack).
    [[nodiscard]] std::size_t writes() const { return writes_; }

private:
    PerformerPort* port_;
    std::size_t writes_ = 0;
};

// The controls on the live engine: the three response parameters and the input gain through
// `Engine::setAuthoredBaseWithoutUndo` (the legacy Live panel's own write), and smoothing through the engine's live
// Sonic runtime. `onSmoothing` is told the new value so the application can keep it in the machine's settings (the
// legacy panel's `onLiveSmoothing`); empty = the engine only.
class EnginePerformerPort final : public PerformerPort {
public:
    explicit EnginePerformerPort(app::Engine& engine, std::function<void(float)> onSmoothing = {})
        : engine_(&engine), onSmoothing_(std::move(onSmoothing)) {}
    [[nodiscard]] std::optional<double> read(PerformerControl id) const override;
    bool write(PerformerControl id, double value) override;
    void reset(PerformerControl id) override;
    [[nodiscard]] std::vector<params::PerformControl> projectControls() const override;
    [[nodiscard]] std::optional<double> readProject(const std::string& parameter) const override;
    bool writeProject(const std::string& parameter, double value) override;

    // ADR-2416: true during a show. A write then changes the value and nothing else: no revision moves, so the project
    // is not marked unsaved (the show's end asks whether to keep the values: `ShowRides`).
    bool quiet = false;
    [[nodiscard]] app::Engine& engine() { return *engine_; }

private:
    // What a take being recorded keeps of a ride: the value it became.
    void recordSmoothing() const;
    void record(const params::IParameter& parameter) const;
    bool ride(params::IParameter& parameter, double value);
    app::Engine* engine_;
    std::function<void(float)> onSmoothing_;
};

} // namespace avgen::ui::studio
