#include "ui/studio/performer_controls.hpp"

#include "app/engine.hpp"
#include "app/take_recorder.hpp"
#include "params/parameter.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <span>

namespace avgen::ui::studio {

namespace {
// The ranges and wording are the retired Live panel's: gain -24..+18 dB, sensitivity 0..1, attack,
// release and smoothing 0.25..4x on a log slider, transients and sustain 0..1.
constexpr PerformerSpec kSpecs[kRiddenControls] = {
    {PerformerControl::Gain, "Gain", "audio/inputGain", "dB", -24.0, 18.0, 0.0, PerformerScale::Linear,
     "The input gain before analysis. Aim for the meter to peak around -12 dBFS when you play hard."},
    {PerformerControl::Sensitivity, "Sensitivity", "sonic/response/sensitivity", "", 0.0, 1.0, 0.5,
     PerformerScale::Linear, "How readily the world answers: lowers the floor quiet sounds must clear."},
    {PerformerControl::Attack, "Attack", "sonic/response/attack", "x", 0.25, 4.0, 1.0, PerformerScale::Log,
     "How quickly a response appears (a multiplier on every attack time)."},
    {PerformerControl::Release, "Release", "sonic/response/release", "x", 0.25, 4.0, 1.0, PerformerScale::Log,
     "How long a response lingers: the feel. A multiplier on every release and decay time."},
    {PerformerControl::Smoothing, "Smoothing", "", "x", 0.25, 4.0, 1.0, PerformerScale::Log,
     "How fast the Sonic Character follows the sound: below 1 snappier, above 1 calmer."},
    {PerformerControl::Transients, "Transients", "sonic/response/transient", "", 0.0, 1.0, 0.5, PerformerScale::Linear,
     "How strongly attacks move the world: the hit signals and MIDI notes. 0 turns every hit off."},
    {PerformerControl::Sustain, "Sustain", "sonic/response/sustain", "", 0.0, 1.0, 0.5, PerformerScale::Linear,
     "How strongly held sound moves the world: bass, level, sustained energy. 0 turns them off."},
    {PerformerControl::HarmonyWheel, "Colour wheel", "harmony/wheel", "wheel", 0.0, 63.0, 0.0, PerformerScale::Linear, ""},
    {PerformerControl::HarmonyTransition, "Chord fade", "harmony/transition", "s", 0.0, 60.0, 0.8, PerformerScale::Linear, ""},
    {PerformerControl::HarmonyHold, "Least hold", "harmony/hold", "s", 0.0, 600.0, 0.5, PerformerScale::Linear, ""},
    {PerformerControl::HarmonyWheelTransition, "Wheel fade", "harmony/wheelTransition", "s", 0.0, 600.0, 2.0,
     PerformerScale::Linear, ""},
    {PerformerControl::HarmonyLock, "Hold colours", "harmony/lock", "switch", 0.0, 1.0, 0.0, PerformerScale::Linear, ""},
};
} // namespace

const PerformerSpec& performerSpec(PerformerControl id) { return kSpecs[static_cast<std::size_t>(id)]; }

PerformerControl performerControlAt(std::size_t index) {
    return kSpecs[std::min(index, kRiddenControls - 1)].id;
}

std::optional<PerformerControl> performerControlFor(std::string_view path) {
    for (const PerformerSpec& s : kSpecs) {
        if (path == s.path) {
            return s.id;
        }
    }
    return std::nullopt;
}

double performerClamp(const PerformerSpec& spec, double value) {
    if (std::isnan(value)) {
        return spec.def;
    }
    return std::clamp(value, spec.lo, spec.hi);
}

double performerNormalized(const PerformerSpec& spec, double value) {
    const double v = performerClamp(spec, value);
    if (spec.scale == PerformerScale::Log) {
        return std::log(v / spec.lo) / std::log(spec.hi / spec.lo);
    }
    return (v - spec.lo) / (spec.hi - spec.lo);
}

double performerFromNormalized(const PerformerSpec& spec, double normalized) {
    const double t = std::clamp(std::isnan(normalized) ? 0.0 : normalized, 0.0, 1.0);
    if (spec.scale == PerformerScale::Log) {
        return spec.lo * std::pow(spec.hi / spec.lo, t);
    }
    return spec.lo + t * (spec.hi - spec.lo);
}

std::string performerText(const PerformerSpec& spec, double value) {
    const double v = performerClamp(spec, value);
    const std::string unit = spec.unit;
    if (unit == "dB") {
        return fmt::format("{:+.1f} dB", v);
    }
    if (unit == "x") {
        return fmt::format("{:.2f}x", v);
    }
    if (unit == "s") {
        return fmt::format("{:.2f} s", v);
    }
    if (unit == "wheel") {
        return fmt::format("{:.0f}", v + 1.0);
    }
    if (unit == "switch") {
        return v >= 0.5 ? "on" : "off";
    }
    return fmt::format("{:.2f}", v);
}

double gainDbToLinear(double db) { return std::clamp(std::pow(10.0, db / 20.0), 0.0, 8.0); }
double gainLinearToDb(double linear) { return 20.0 * std::log10(std::max(linear, 1e-4)); }

// ---- the controls ---------------------------------------------------------------------------------------------------

std::vector<PerformerState> PerformerControls::read() const {
    std::vector<PerformerState> out;
    out.reserve(kPerformerControls);
    for (const PerformerSpec& spec : std::span(kSpecs).first<kPerformerControls>()) {
        PerformerState s;
        s.id = spec.id;
        if (const auto v = port_->read(spec.id)) {
            s.available = true;
            s.value = performerClamp(spec, *v);
            s.normalized = performerNormalized(spec, s.value);
            s.text = performerText(spec, s.value);
        }
        out.push_back(std::move(s));
    }
    return out;
}

bool PerformerControls::set(PerformerControl id, double value) {
    const PerformerSpec& spec = performerSpec(id);
    if (!port_->read(id)) { // not in this project: nothing to write
        return false;
    }
    const bool changed = port_->write(id, performerClamp(spec, value));
    if (changed) {
        ++writes_;
    }
    return changed;
}

bool PerformerControls::setNormalized(PerformerControl id, double normalized) {
    return set(id, performerFromNormalized(performerSpec(id), normalized));
}

void PerformerControls::resetAll() {
    for (const PerformerSpec& spec : std::span(kSpecs).first<kPerformerControls>()) {
        if (port_->read(spec.id)) {
            port_->reset(spec.id);
        }
    }
}

// ---- the engine's port ----------------------------------------------------------------------------------------------

std::optional<double> EnginePerformerPort::read(PerformerControl id) const {
    if (id == PerformerControl::Smoothing) {
        return static_cast<double>(engine_->liveSonicSmoothing());
    }
    const params::IParameter* p = engine_->params().find(performerSpec(id).path);
    if (p == nullptr) {
        return std::nullopt;
    }
    const double v = static_cast<double>(p->baseComponent(0));
    return id == PerformerControl::Gain ? gainLinearToDb(v) : v;
}

bool EnginePerformerPort::write(PerformerControl id, double value) {
    if (id == PerformerControl::Smoothing) {
        const float v = static_cast<float>(value);
        const bool changed = std::abs(engine_->liveSonicSmoothing() - v) > 1e-6f;
        engine_->setLiveSonicSmoothing(v);
        if (changed) {
            record(id);
        }
        if (onSmoothing_) {
            onSmoothing_(v);
        }
        return changed;
    }
    params::IParameter* p = engine_->params().find(performerSpec(id).path);
    if (p == nullptr) {
        return false;
    }
    const double linear = id == PerformerControl::Gain ? gainDbToLinear(value) : value;
    if (quiet) {
        // ADR-2416: a ride during a show does not mark the project unsaved; the show's end asks what to keep.
        const float before = p->baseComponent(0);
        p->setBaseComponent(0, static_cast<float>(linear));
        const bool changed = p->baseComponent(0) != before;
        if (changed) {
            record(id);
        }
        return changed;
    }
    const bool changed = engine_->setAuthoredBaseWithoutUndo(*p, 0, static_cast<float>(linear));
    if (changed) {
        record(id);
    }
    return changed;
}

void EnginePerformerPort::reset(PerformerControl id) {
    if (id == PerformerControl::Smoothing) {
        write(id, performerSpec(id).def);
        return;
    }
    if (id == PerformerControl::Gain) {
        write(id, performerSpec(id).def); // 0 dB: the parameter's own default is 1.0
        return;
    }
    if (params::IParameter* p = engine_->params().find(performerSpec(id).path)) {
        engine_->resetAuthoredToDefaultWithoutUndo(*p);
        record(id);
    }
}

void EnginePerformerPort::record(PerformerControl id) const {
    app::TakeRecorder* recorder = engine_->takeRecorder();
    if (recorder == nullptr) {
        return;
    }
    if (id == PerformerControl::Smoothing) {
        const std::array<float, 1> v{engine_->liveSonicSmoothing()};
        recorder->moved(app::kSmoothingPath, v);
    } else if (const params::IParameter* p = engine_->params().find(performerSpec(id).path)) {
        const std::array<float, 1> v{p->baseComponent(0)};
        recorder->moved(p->path(), v);
    }
}

} // namespace avgen::ui::studio
