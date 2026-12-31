#include "signals/source.hpp"

#include "signals/conditioned_signal.hpp"
#include "signals/publish_source.hpp"

#include "signals/beat_grid.hpp"

#include "sonic/interpret_source.hpp"

#include "core/log.hpp"
#include "core/rng.hpp"
#include "params/processor.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <nlohmann/json.hpp>
#include <numbers>
#include <string_view>
#include <utility>

namespace avgen::signals {

using nlohmann::json;
using params::ParamDesc;
using params::Parameter;
using params::ParameterSet;

namespace {

// ---- parameter helpers ---------------------------------------------------------------------

Parameter<float>* addFloat(ParameterSet& params, std::string path, float defaultValue, float hardMin,
                           float hardMax, float softMin = 0.0f, float softMax = 0.0f) {
    return &params.add(ParamDesc<float>{.path = std::move(path),
                                        .defaultValue = defaultValue,
                                        .hardMin = hardMin,
                                        .hardMax = hardMax,
                                        .softMin = softMin,
                                        .softMax = softMax});
}

Parameter<bool>* addBool(ParameterSet& params, std::string path, bool defaultValue) {
    return &params.add(ParamDesc<bool>{
        .path = std::move(path), .defaultValue = defaultValue, .hardMin = false, .hardMax = true});
}

template <typename T>
void removeParam(ParameterSet& params, Parameter<T>*& param) {
    if (param != nullptr) {
        params.remove(param->path());
        param = nullptr;
    }
}

// ---- hashing -------------------------------------------------------------------------------

// splitmix64 finaliser: turns structured integers (seed, lattice index) into well-mixed seeds.
constexpr std::uint64_t mix64(std::uint64_t x) {
    x ^= x >> 30u;
    x *= 0xBF58476D1CE4E5B9ULL;
    x ^= x >> 27u;
    x *= 0x94D049BB133111EBULL;
    x ^= x >> 31u;
    return x;
}

// Uniform lattice value in [0,1) for (seed, index); the same on every platform (PCG32).
float latticeValue(std::uint32_t seed, std::int64_t index) {
    const std::uint64_t key = (static_cast<std::uint64_t>(seed) << 32u) ^ static_cast<std::uint64_t>(index);
    return Rng(mix64(key)).nextFloat();
}

constexpr std::uint64_t kSampleHoldSalt = 0x5A17E5EEDC0FFEE1ULL;

// ---- enum names ----------------------------------------------------------------------------

template <typename E>
struct EnumName {
    E value;
    std::string_view name;
};

constexpr std::array<EnumName<LfoShape>, 5> kShapeNames{{{LfoShape::Sine, "sine"},
                                                         {LfoShape::Triangle, "triangle"},
                                                         {LfoShape::Saw, "saw"},
                                                         {LfoShape::Square, "square"},
                                                         {LfoShape::SampleHold, "samplehold"}}};
constexpr std::array<EnumName<KeyInterpolation>, 3> kInterpNames{{{KeyInterpolation::Step, "step"},
                                                                  {KeyInterpolation::Linear, "linear"},
                                                                  {KeyInterpolation::Smooth, "smooth"}}};
constexpr std::array<EnumName<TimelineMode>, 2> kTimelineModeNames{
    {{TimelineMode::Value, "value"}, {TimelineMode::Event, "event"}}};

template <typename E, std::size_t N>
std::string_view enumToString(const std::array<EnumName<E>, N>& table, E value) {
    for (const auto& entry : table) {
        if (entry.value == value) {
            return entry.name;
        }
    }
    return table[0].name;
}

template <typename E, std::size_t N>
Result<E> enumFromString(const std::array<EnumName<E>, N>& table, std::string_view name, const char* key) {
    for (const auto& entry : table) {
        if (entry.name == name) {
            return entry.value;
        }
    }
    return fail("unknown value '{}' for '{}'", name, key);
}

// Optional keys: missing leaves `out` unchanged; wrong type or unknown name is an error.
template <typename E, std::size_t N>
Result<void> readEnum(const json& j, const char* key, const std::array<EnumName<E>, N>& table, E& out) {
    const auto it = j.find(key);
    if (it == j.end()) {
        return {};
    }
    if (!it->is_string()) {
        return fail("'{}' must be a string", key);
    }
    auto value = enumFromString(table, it->get<std::string>(), key);
    if (!value) {
        return std::unexpected(value.error());
    }
    out = *value;
    return {};
}

Result<void> readString(const json& j, const char* key, std::string& out) {
    const auto it = j.find(key);
    if (it == j.end()) {
        return {};
    }
    if (!it->is_string()) {
        return fail("'{}' must be a string", key);
    }
    out = it->get<std::string>();
    return {};
}

Result<void> readSeed(const json& j, const char* key, std::uint32_t& out) {
    const auto it = j.find(key);
    if (it == j.end()) {
        return {};
    }
    if (!it->is_number_integer() || it->get<std::int64_t>() < 0 ||
        it->get<std::int64_t>() > static_cast<std::int64_t>(UINT32_MAX)) {
        return fail("'{}' must be an unsigned 32-bit integer", key);
    }
    out = it->get<std::uint32_t>();
    return {};
}

Result<void> readDouble(const json& j, const char* key, double& out) {
    const auto it = j.find(key);
    if (it == j.end()) {
        return {};
    }
    if (!it->is_number()) {
        return fail("'{}' must be a number", key);
    }
    out = it->get<double>();
    return {};
}

Result<void> requireObject(const json& j, const char* what) {
    if (!j.is_object()) {
        return fail("{} settings must be a JSON object", what);
    }
    return {};
}

double fractionalPart(double x, double& integerPart) {
    integerPart = std::floor(x);
    return x - integerPart;
}

} // namespace

// ============================================================================================
// LfoSource
// ============================================================================================

LfoSource::LfoSource(std::string name, LfoShape shape)
    : Source(std::move(name))
    , shape_(shape) {}

void LfoSource::attach(SignalBus& bus, ParameterSet& params) {
    unipolar_ = bus.declare("lfo." + name_, 0.0f, 1.0f);
    bipolar_ = bus.declare("lfo." + name_ + ".bipolar", -1.0f, 1.0f);
    const std::string prefix = parameterPrefix();
    rate_ = addFloat(params, prefix + "rate", 0.5f, 0.0f, 100.0f, 0.01f, 20.0f);
    phase_ = addFloat(params, prefix + "phase", 0.0f, 0.0f, 1.0f);
    pulseWidth_ = addFloat(params, prefix + "pulseWidth", 0.5f, 0.0f, 1.0f);
    beatSync_ = addBool(params, prefix + "beatSync", false);
    beatsPerCycle_ = addFloat(params, prefix + "beatsPerCycle", 1.0f, 0.25f, 1024.0f, 0.25f, 16.0f);
}

void LfoSource::detach(ParameterSet& params) {
    removeParam(params, rate_);
    removeParam(params, phase_);
    removeParam(params, pulseWidth_);
    removeParam(params, beatSync_);
    removeParam(params, beatsPerCycle_);
}

void LfoSource::update(SignalBus& bus, const SourceContext& context) {
    sample(bus, context);
}

void LfoSource::sample(SignalBus& bus, const SourceContext& context) const {
    if (rate_ == nullptr) {
        return;
    }
    const auto offset = static_cast<double>(phase_->value());
    double position = 0.0;
    if (beatSync_->value() && context.tempoBpm > 0.0f) {
        // ADR-896: the musical position, so a cycle of beatsPerBar beats begins on a downbeat.
        position = context.musicalBeats / static_cast<double>(std::max(beatsPerCycle_->value(), 0.25f)) + offset;
    } else {
        position = context.time.renderTime * static_cast<double>(rate_->value()) + offset;
    }
    double cycle = 0.0;
    const auto phase = static_cast<float>(fractionalPart(position, cycle));
    const auto cycleIndex = static_cast<std::uint64_t>(static_cast<std::int64_t>(cycle));
    const float u = evaluate(shape_, phase, pulseWidth_->value(), cycleIndex);
    bus.set(unipolar_, u);
    bus.set(bipolar_, 2.0f * u - 1.0f);
}

float LfoSource::evaluate(LfoShape shape, float phase, float pulseWidth, std::uint64_t seed) {
    switch (shape) {
    case LfoShape::Sine:
        return 0.5f - 0.5f * std::cos(2.0f * std::numbers::pi_v<float> * phase);
    case LfoShape::Triangle:
        return 1.0f - std::abs(2.0f * phase - 1.0f);
    case LfoShape::Saw:
        return phase;
    case LfoShape::Square:
        return phase < pulseWidth ? 1.0f : 0.0f;
    case LfoShape::SampleHold:
        // One hashed value per integer cycle: `seed` carries the cycle index.
        return Rng(kSampleHoldSalt ^ seed).nextFloat();
    }
    return 0.0f;
}

json LfoSource::settingsToJson() const {
    return json{{"shape", enumToString(kShapeNames, shape_)}};
}

Result<void> LfoSource::settingsFromJson(const json& j) {
    if (auto r = requireObject(j, "lfo"); !r) {
        return r;
    }
    LfoShape shape = shape_;
    if (auto r = readEnum(j, "shape", kShapeNames, shape); !r) {
        return fail("lfo '{}': {}", name_, r.error().message);
    }
    shape_ = shape;
    return {};
}

std::vector<std::string> LfoSource::outputs() const {
    return {"lfo." + name_, "lfo." + name_ + ".bipolar"};
}

// ============================================================================================
// EnvelopeSource
// ============================================================================================

EnvelopeSource::EnvelopeSource(std::string name, std::string trigger)
    : Source(std::move(name))
    , trigger_(std::move(trigger)) {}

void EnvelopeSource::attach(SignalBus& bus, ParameterSet& params) {
    output_ = bus.declare("env." + name_, 0.0f, 1.0f);
    if (const auto id = bus.find(trigger_)) {
        triggerId_ = *id;
        triggerResolved_ = true;
    }
    const std::string prefix = parameterPrefix();
    attackMs_ = addFloat(params, prefix + "attackMs", 10.0f, 0.0f, 60000.0f, 0.0f, 2000.0f);
    decayMs_ = addFloat(params, prefix + "decayMs", 150.0f, 0.0f, 60000.0f, 0.0f, 2000.0f);
    sustain_ = addFloat(params, prefix + "sustain", 0.4f, 0.0f, 1.0f);
    holdMs_ = addFloat(params, prefix + "holdMs", 100.0f, 0.0f, 60000.0f, 0.0f, 2000.0f);
    releaseMs_ = addFloat(params, prefix + "releaseMs", 300.0f, 0.0f, 60000.0f, 0.0f, 5000.0f);
}

void EnvelopeSource::detach(ParameterSet& params) {
    removeParam(params, attackMs_);
    removeParam(params, decayMs_);
    removeParam(params, sustain_);
    removeParam(params, holdMs_);
    removeParam(params, releaseMs_);
}

void EnvelopeSource::setTrigger(std::string trigger) {
    trigger_ = std::move(trigger);
    triggerId_ = kInvalidSignal;
    triggerResolved_ = false;
}

void EnvelopeSource::reset() {
    stage_ = Stage::Idle;
    level_ = 0.0f;
    stageTime_ = 0.0f;
}

// Linear segments with full-scale slopes: attack climbs at 1/attackMs so a fresh trigger reaches
// 1 exactly at attackMs (a retrigger continues from the current level without a jump), decay
// falls at (1 - sustain)/decayMs, hold sits at sustain for holdMs, release falls at
// sustain/releaseMs. One frame may cross several stages; leftover time carries over, except
// past the end of the attack (ADR-1601, ADR-900's rule).
//
// ADR-1601: the trigger is taken BEFORE stepping, and the attack is credited from the start of
// the frame the trigger arrived in, as a route chain credits an event's rise (ADR-900). The frame
// the attack completes in shows the full level and the decay runs from the next frame, so an
// instant attack publishes 1.0 on its trigger's own frame at any frame rate. It used to step
// first and see the trigger after, which published the pre-trigger level on the event frame and
// 1 - dt/decay-or-release on the next: one frame late, with a frame-rate-dependent peak.
void EnvelopeSource::update(SignalBus& bus, const SourceContext& context) {
    if (attackMs_ == nullptr) {
        return;
    }
    if (!triggerResolved_) {
        if (const auto id = bus.find(trigger_)) {
            triggerId_ = *id;
            triggerResolved_ = true;
        }
    }
    if (triggerResolved_ && bus.event(triggerId_)) {
        stage_ = Stage::Attack;
        stageTime_ = 0.0f;
    }

    float remaining = static_cast<float>(context.time.deltaTime * 1000.0);
    const float sustain = sustain_->value();
    for (int guard = 0; (remaining > 0.0f || (guard == 0 && stage_ == Stage::Attack)) && stage_ != Stage::Idle && guard < 8;
         ++guard) {
        switch (stage_) {
        case Stage::Attack: {
            const float attack = attackMs_->value();
            const float needed = attack <= 0.0f ? 0.0f : (1.0f - level_) * attack;
            if (remaining >= needed) {
                // The frame the rise completes in shows it in full; the decay starts next frame.
                level_ = 1.0f;
                remaining = 0.0f;
                stage_ = Stage::Decay;
            } else {
                level_ += remaining / attack;
                remaining = 0.0f;
            }
            break;
        }
        case Stage::Decay: {
            const float decay = decayMs_->value();
            const float slope = decay <= 0.0f ? 0.0f : (1.0f - sustain) / decay; // per ms
            const float needed = slope <= 0.0f ? 0.0f : std::max(level_ - sustain, 0.0f) / slope;
            if (remaining >= needed) {
                level_ = sustain;
                remaining -= needed;
                stage_ = Stage::Hold;
                stageTime_ = 0.0f;
            } else {
                level_ -= remaining * slope;
                remaining = 0.0f;
            }
            break;
        }
        case Stage::Hold: {
            level_ = sustain;
            const float needed = std::max(holdMs_->value() - stageTime_, 0.0f);
            if (remaining >= needed) {
                remaining -= needed;
                stage_ = Stage::Release;
                stageTime_ = 0.0f;
            } else {
                stageTime_ += remaining;
                remaining = 0.0f;
            }
            break;
        }
        case Stage::Release: {
            const float release = releaseMs_->value();
            const float slope = (release <= 0.0f || sustain <= 0.0f) ? 0.0f : sustain / release; // per ms
            const float needed = slope <= 0.0f ? 0.0f : level_ / slope;
            if (remaining >= needed) {
                level_ = 0.0f;
                remaining = 0.0f;
                stage_ = Stage::Idle;
            } else {
                level_ -= remaining * slope;
                remaining = 0.0f;
            }
            break;
        }
        case Stage::Idle:
            break;
        }
    }
    level_ = std::clamp(level_, 0.0f, 1.0f);
    bus.set(output_, level_);
}

json EnvelopeSource::settingsToJson() const {
    return json{{"trigger", trigger_}};
}

Result<void> EnvelopeSource::settingsFromJson(const json& j) {
    if (auto r = requireObject(j, "envelope"); !r) {
        return r;
    }
    std::string trigger = trigger_;
    if (auto r = readString(j, "trigger", trigger); !r) {
        return fail("envelope '{}': {}", name_, r.error().message);
    }
    if (trigger != trigger_) {
        setTrigger(std::move(trigger));
    }
    return {};
}

std::vector<std::string> EnvelopeSource::outputs() const {
    return {"env." + name_};
}

// ============================================================================================
// NoiseSource
// ============================================================================================

NoiseSource::NoiseSource(std::string name, std::uint32_t seed)
    : Source(std::move(name))
    , seed_(seed) {}

void NoiseSource::attach(SignalBus& bus, ParameterSet& params) {
    output_ = bus.declare("noise." + name_, 0.0f, 1.0f);
    const std::string prefix = parameterPrefix();
    rate_ = addFloat(params, prefix + "rate", 1.0f, 0.01f, 100.0f, 0.01f, 20.0f);
    smoothness_ = addFloat(params, prefix + "smoothness", 1.0f, 0.0f, 1.0f);
}

void NoiseSource::detach(ParameterSet& params) {
    removeParam(params, rate_);
    removeParam(params, smoothness_);
}

void NoiseSource::update(SignalBus& bus, const SourceContext& context) {
    sample(bus, context);
}

void NoiseSource::sample(SignalBus& bus, const SourceContext& context) const {
    if (rate_ == nullptr) {
        return;
    }
    bus.set(output_, evaluate(context.time.renderTime, rate_->value(), smoothness_->value(), seed_));
}

float NoiseSource::evaluate(double time, float rate, float smoothness, std::uint32_t seed) {
    double cell = 0.0;
    const auto t = static_cast<float>(fractionalPart(time * static_cast<double>(rate), cell));
    const auto index = static_cast<std::int64_t>(cell);
    const float v0 = latticeValue(seed, index);
    const float v1 = latticeValue(seed, index + 1);
    const float blend = t * t * (3.0f - 2.0f * t);
    const float smooth = v0 + (v1 - v0) * blend;
    const float step = v0;
    const float mix = std::clamp(smoothness, 0.0f, 1.0f);
    return step + (smooth - step) * mix;
}

json NoiseSource::settingsToJson() const {
    return json{{"seed", seed_}};
}

Result<void> NoiseSource::settingsFromJson(const json& j) {
    if (auto r = requireObject(j, "noise"); !r) {
        return r;
    }
    std::uint32_t seed = seed_;
    if (auto r = readSeed(j, "seed", seed); !r) {
        return fail("noise '{}': {}", name_, r.error().message);
    }
    seed_ = seed;
    return {};
}

std::vector<std::string> NoiseSource::outputs() const {
    return {"noise." + name_};
}

json Source::position() const { return {}; }
void Source::resumeAt(const json& /*position*/) {}

// ============================================================================================
// RandomSource
// ============================================================================================

RandomSource::RandomSource(std::string name, std::string trigger, std::uint32_t seed)
    : Source(std::move(name))
    , trigger_(std::move(trigger))
    , seed_(seed) {}

void RandomSource::attach(SignalBus& bus, ParameterSet& params) {
    output_ = bus.declare("random." + name_, 0.0f, 1.0f);
    shown_.clear();
    for (std::uint32_t k = 0; k < steps_; ++k) {
        shown_.push_back(bus.declare(fmt::format("random.{}.{}", name_, k), 0.0f, 1.0f));
    }
    if (const auto id = bus.find(trigger_)) {
        triggerId_ = *id;
        triggerResolved_ = true;
    }
    slewMs_ = addFloat(params, parameterPrefix() + "slewMs", 0.0f, 0.0f, 5000.0f);
}

void RandomSource::detach(ParameterSet& params) {
    removeParam(params, slewMs_);
}

void RandomSource::setTrigger(std::string trigger) {
    trigger_ = std::move(trigger);
    triggerId_ = kInvalidSignal;
    triggerResolved_ = false;
}

void RandomSource::reset() {
    count_ = 0;
    step_ = start_;
    shares_.assign(steps_, 0.0f);
    if (steps_ > 0) {
        shares_[step_] = 1.0f;
    }
    from_ = shares_;
    faded_ = 0.0;
    high_ = false;
    heard_ = 0.0;
    target_ = steps_ > 0 ? valueOf(step_) : 0.0f;
    value_ = target_;
}

// Another of the steps, by the seed and the count alone.
void RandomSource::choose() {
    Rng rng(seed_ ^ (count_ * 0x9e3779b9u + 0x85ebca6bu));
    rng.nextFloat();
    const auto k = std::min(static_cast<std::uint32_t>(rng.nextFloat() * static_cast<float>(steps_ - 1)), steps_ - 2);
    step_ = k < step_ ? k : k + 1;
    target_ = valueOf(step_);
    from_ = shares_;
    faded_ = 0.0;
}

void RandomSource::fade(double dt) {
    faded_ += std::max(dt, 0.0);
    const float t = fadeSeconds_ > 0.0f ? std::min(static_cast<float>(faded_) / fadeSeconds_, 1.0f) : 1.0f;
    const float eased = t * t * (3.0f - 2.0f * t);
    for (std::uint32_t k = 0; k < steps_; ++k) {
        const float to = k == step_ ? 1.0f : 0.0f;
        shares_[k] = t >= 1.0f ? to : from_[k] + (to - from_[k]) * eased;
    }
}

json RandomSource::position() const {
    if (steps_ == 0) {
        return {};
    }
    return json{{"count", count_}, {"step", step_}, {"from", from_}, {"shares", shares_}, {"faded", faded_},
                {"value", value_}, {"high", high_}, {"heard", heard_}};
}

void RandomSource::resumeAt(const json& p) {
    if (steps_ == 0 || !p.is_object()) {
        return;
    }
    try {
        const auto step = p.at("step").get<std::uint32_t>();
        auto from = p.at("from").get<std::vector<float>>();
        auto shares = p.at("shares").get<std::vector<float>>();
        if (step >= steps_ || from.size() != steps_ || shares.size() != steps_) {
            return; // the choices are others now
        }
        count_ = p.at("count").get<std::uint32_t>();
        faded_ = p.at("faded").get<double>();
        value_ = p.at("value").get<float>();
        high_ = p.at("high").get<bool>();
        heard_ = p.at("heard").get<double>();
        step_ = step;
        from_ = std::move(from);
        shares_ = std::move(shares);
        target_ = valueOf(step_);
    } catch (const json::exception& e) {
        log::warn("random '{}': its place could not be read: {}", name_, e.what());
    }
}

void RandomSource::update(SignalBus& bus, const SourceContext& context) {
    if (slewMs_ == nullptr) {
        return;
    }
    if (!triggerResolved_) {
        if (const auto id = bus.find(trigger_)) {
            triggerId_ = *id;
            triggerResolved_ = true;
        }
    }
    bool fired = false;
    if (triggerResolved_) {
        const bool high = !bus.info(triggerId_).isEvent && bus.value(triggerId_) > 0.5f;
        fired = bus.event(triggerId_) || (high && !high_ && heard_ > kSettled);
        high_ = high;
        heard_ += std::max(context.time.deltaTime, 0.0);
    }
    if (steps_ > 0) {
        fade(context.time.deltaTime);
    }
    if (fired && steps_ > 0) {
        choose();
        ++count_;
        fade(0.0);
    } else if (fired) {
        // The k-th trigger since reset yields the k-th value of the seeded sequence, whatever
        // happened in between (replayed from the seed; triggers are sparse so O(k) is fine).
        if (cycle_ > 1) { // ADR-2103: a cycle, not a random value
            target_ = static_cast<float>(count_ % cycle_) / static_cast<float>(cycle_ - 1);
        } else {
            Rng rng(seed_);
            for (std::uint32_t i = 0; i < count_; ++i) {
                rng.nextFloat();
            }
            target_ = rng.nextFloat();
        }
        ++count_;
    }
    const float slew = slewMs_->value();
    if (slew <= 0.0f) {
        value_ = target_;
    } else {
        value_ += (target_ - value_) * params::smoothingCoefficient(slew, context.time.deltaTime);
    }
    bus.set(output_, value_);
    for (std::uint32_t k = 0; k < shown_.size(); ++k) { // each over the ones under it: what is left of it once they are covered
        float under = 0.0f;
        for (std::uint32_t i = 0; i <= k; ++i) {
            under += shares_[i];
        }
        bus.set(shown_[k], shares_[k] > 0.0f ? std::min(shares_[k] / under, 1.0f) : 0.0f);
    }
}

json RandomSource::settingsToJson() const {
    json j{{"trigger", trigger_}, {"seed", seed_}};
    if (steps_ > 0) { // ADR-3421
        j["steps"] = steps_;
        j["start"] = start_;
        j["fadeSeconds"] = fadeSeconds_;
    }
    if (cycle_ > 1) {
        j["cycle"] = cycle_; // ADR-2103
    }
    return j;
}

Result<void> RandomSource::settingsFromJson(const json& j) {
    if (auto r = requireObject(j, "random"); !r) {
        return r;
    }
    std::string trigger = trigger_;
    std::uint32_t seed = seed_;
    if (auto r = readString(j, "trigger", trigger); !r) {
        return fail("random '{}': {}", name_, r.error().message);
    }
    if (auto r = readSeed(j, "seed", seed); !r) {
        return fail("random '{}': {}", name_, r.error().message);
    }
    std::uint32_t cycle = 0; // ADR-2103
    if (j.contains("cycle")) {
        const json& c = j["cycle"];
        if (!c.is_number_integer() || c.get<std::int64_t>() < 0 || c.get<std::int64_t>() > 64) {
            return fail("random '{}': 'cycle' must be an integer in [0, 64]", name_);
        }
        cycle = static_cast<std::uint32_t>(c.get<std::int64_t>());
    }
    const auto whole = [&](const char* key, std::int64_t most, std::uint32_t now) -> Result<std::uint32_t> { // left out: as it is
        const auto it = j.find(key);
        if (it == j.end()) {
            return now;
        }
        if (!it->is_number_integer() || it->get<std::int64_t>() < 0 || it->get<std::int64_t>() > most) {
            return fail("random '{}': '{}' must be a whole number from 0 to {}", name_, key, most);
        }
        return static_cast<std::uint32_t>(it->get<std::int64_t>());
    };
    const auto steps = whole("steps", 64, steps_); // ADR-3421
    if (!steps) {
        return std::unexpected(steps.error());
    }
    if (*steps == 1 || (*steps > 0 && cycle > 1)) {
        return fail("random '{}': {}", name_, *steps == 1 ? "'steps' needs 2 or more to choose from" : "'steps' and 'cycle' exclude each other");
    }
    const auto start = whole("start", *steps > 0 ? *steps - 1 : 0, start_ < *steps ? start_ : 0);
    if (!start) {
        return std::unexpected(start.error());
    }
    float fadeSeconds = fadeSeconds_;
    if (const auto it = j.find("fadeSeconds"); it != j.end()) {
        if (!it->is_number() || !(it->get<float>() >= 0.0f) || it->get<float>() > 600.0f) {
            return fail("random '{}': 'fadeSeconds' must be a number from 0 to 600", name_);
        }
        fadeSeconds = it->get<float>();
    }
    if (trigger != trigger_) {
        setTrigger(std::move(trigger));
        high_ = false;
        heard_ = 0.0;
    }
    seed_ = seed;
    cycle_ = cycle;
    const bool others = steps_ != *steps || start_ != *start;
    steps_ = *steps;
    start_ = *start;
    fadeSeconds_ = fadeSeconds;
    if (others) {
        shown_.clear(); // `attach` declares the steps
        reset();
    }
    return {};
}

std::vector<std::string> RandomSource::outputs() const {
    std::vector<std::string> out{"random." + name_};
    for (std::uint32_t k = 0; k < steps_; ++k) {
        out.push_back(fmt::format("random.{}.{}", name_, k));
    }
    return out;
}

// ============================================================================================
// TimelineSource
// ============================================================================================

TimelineSource::TimelineSource(std::string name)
    : Source(std::move(name)) {}

void TimelineSource::attach(SignalBus& bus, ParameterSet& params) {
    const bool event = mode_ == TimelineMode::Event;
    output_ = bus.declare("timeline." + name_, 0.0f, 1.0f, event);
    // `declare` keeps the kind a name was first declared with; a source whose mode has changed since
    // (a reload, an edit) re-states it, so everything that asks the bus what an event is agrees.
    bus.setEventKind(output_, event);
    const std::string prefix = parameterPrefix();
    offset_ = addFloat(params, prefix + "offset", 0.0f, -3600.0f, 3600.0f, -60.0f, 60.0f);
    scale_ = addFloat(params, prefix + "scale", 1.0f, 0.01f, 100.0f);
}

void TimelineSource::detach(ParameterSet& params) {
    removeParam(params, offset_);
    removeParam(params, scale_);
}

double TimelineSource::sourceTime(double pieceTime) const {
    const double offset = offset_ != nullptr ? static_cast<double>(offset_->value()) : 0.0;
    const double scale = scale_ != nullptr ? static_cast<double>(scale_->value()) : 1.0;
    return (pieceTime + offset) * scale;
}

void TimelineSource::publish(SignalBus& bus, const SourceContext& context, bool inclusive) const {
    if (offset_ == nullptr) {
        return;
    }
    const double to = sourceTime(context.time.renderTime);
    if (mode_ == TimelineMode::Value) {
        bus.set(output_, evaluate(to));
        return;
    }
    // ADR-900: a hit fires on the frame whose interval (previous instant, this instant] holds it. A
    // frame with no interval (dt = 0) is the first after a reset, where the instant itself counts.
    const double from = sourceTime(context.time.renderTime - context.time.deltaTime);
    const auto hit = hitBetween(from, to, inclusive && !(context.time.deltaTime > 0.0));
    bus.setEvent(output_, hit.has_value(), hit.value_or(0.0f));
}

void TimelineSource::update(SignalBus& bus, const SourceContext& context) {
    publish(bus, context, fresh_);
    fresh_ = false;
}

void TimelineSource::sample(SignalBus& bus, const SourceContext& context) const {
    // A replay's one frame without an interval is its first (step 0, dt = 0), which is a fresh start.
    publish(bus, context, true);
}

std::optional<float> TimelineSource::hitBetween(double from, double to, bool inclusive) const {
    if (keys_.empty()) {
        return std::nullopt;
    }
    constexpr double kEps = 1e-9;
    std::optional<float> best;
    // Keys with time in (a, b], or [a, b] when `closedLow`; only a positive value is a hit.
    const auto scan = [&](double a, double b, bool closedLow) {
        auto it = std::lower_bound(keys_.begin(), keys_.end(), a - kEps,
                                   [](const Keyframe& k, double t) { return k.time < t; });
        for (; it != keys_.end() && it->time <= b + kEps; ++it) {
            if (!closedLow && it->time <= a + kEps) {
                continue;
            }
            if (it->value > 0.0f) {
                best = best ? std::max(*best, it->value) : it->value;
            }
        }
    };
    const bool instant = !(to > from);
    if (instant && !inclusive) {
        return std::nullopt;
    }
    if (loopLength_ <= 0.0) {
        if (instant) {
            scan(to, to, true);
        } else {
            scan(from, to, false);
        }
        return best;
    }
    const double length = loopLength_;
    const auto local = [length](double t) {
        const double r = std::fmod(t, length);
        return r < 0.0 ? r + length : r;
    };
    if (instant) {
        scan(local(to), local(to), true);
        return best;
    }
    const double c0 = std::floor(from / length);
    const double c1 = std::floor(to / length);
    if (c1 - c0 >= 2.0) {
        // An interval longer than a whole loop crosses every hit in it at least once.
        scan(0.0, length, true);
        return best;
    }
    for (double c = c0; c <= c1; c += 1.0) {
        const double start = c * length;
        const bool first = c == c0;
        const double a = first ? from - start : 0.0;
        const double b = std::min(to, start + length) - start;
        if (b >= a) {
            scan(a, b, !first);
        }
    }
    return best;
}

std::vector<std::pair<double, double>> TimelineSource::positiveSpans(double start, double end) const {
    std::vector<std::pair<double, double>> spans;
    if (keys_.empty() || !(end > start)) {
        return spans;
    }
    const double scale = scale_ != nullptr ? static_cast<double>(scale_->value()) : 1.0;
    const double offset = offset_ != nullptr ? static_cast<double>(offset_->value()) : 0.0;
    const auto toPiece = [&](double s) { return s / scale - offset; };
    const double s0 = sourceTime(start);
    const double s1 = sourceTime(end);
    const auto add = [&](double a, double b) {
        a = std::max(a, s0);
        b = std::min(b, s1);
        if (!(b > a)) {
            return;
        }
        const double pa = toPiece(a);
        const double pb = toPiece(b);
        if (!spans.empty() && std::abs(spans.back().second - pa) <= 1e-9) {
            spans.back().second = pb; // continuous with the span before it
        } else {
            spans.emplace_back(pa, pb);
        }
    };
    // Where the curve crosses zero between two keys (local times): bisected on the curve itself,
    // so Smooth segments are placed as exactly as Linear ones.
    const auto crossing = [this](double a, double b, bool rising) {
        for (int i = 0; i < 48; ++i) {
            const double m = 0.5 * (a + b);
            if ((evaluate(m) > 0.0f) == rising) {
                b = m;
            } else {
                a = m;
            }
        }
        return 0.5 * (a + b);
    };
    // One pass over the keys, shifted by `base`; `lo`/`hi` bound the holds before the first key and
    // after the last (a loop's own extent, or unbounded).
    const auto pass = [&](double base, double lo, double hi) {
        if (keys_.front().value > 0.0f) {
            add(base + lo, base + keys_.front().time);
        }
        for (std::size_t i = 0; i + 1 < keys_.size(); ++i) {
            const Keyframe& k = keys_[i];
            const Keyframe& n = keys_[i + 1];
            const bool pk = k.value > 0.0f;
            const bool pn = n.value > 0.0f;
            if (k.interpolation == KeyInterpolation::Step || (pk && pn)) {
                if (pk) {
                    add(base + k.time, base + n.time);
                }
            } else if (pk) {
                add(base + k.time, base + crossing(k.time, n.time, false));
            } else if (pn) {
                add(base + crossing(k.time, n.time, true), base + n.time);
            }
        }
        if (keys_.back().value > 0.0f) {
            add(base + keys_.back().time, base + hi);
        }
    };
    constexpr double kInf = std::numeric_limits<double>::infinity();
    if (loopLength_ <= 0.0) {
        pass(0.0, -kInf, kInf);
        return spans;
    }
    const double first = std::floor(s0 / loopLength_);
    const double last = std::floor(s1 / loopLength_);
    for (double c = first; c <= last && c - first < 100000.0; c += 1.0) {
        pass(c * loopLength_, 0.0, loopLength_);
    }
    return spans;
}

void TimelineSource::addKey(Keyframe key) {
    const auto pos = std::upper_bound(keys_.begin(), keys_.end(), key.time,
                                      [](double time, const Keyframe& k) { return time < k.time; });
    keys_.insert(pos, key);
}

void TimelineSource::sortKeys() {
    std::stable_sort(keys_.begin(), keys_.end(),
                     [](const Keyframe& a, const Keyframe& b) { return a.time < b.time; });
}

float TimelineSource::evaluate(double time) const {
    if (keys_.empty()) {
        return 0.0f;
    }
    if (loopLength_ > 0.0) {
        time = std::fmod(time, loopLength_);
        if (time < 0.0) {
            time += loopLength_;
        }
    }
    if (time <= keys_.front().time) {
        return keys_.front().value;
    }
    if (time >= keys_.back().time) {
        return keys_.back().value;
    }
    // Last key with key.time <= time; the segment's interpolation comes from that (left) key.
    const auto next = std::upper_bound(keys_.begin(), keys_.end(), time,
                                       [](double t, const Keyframe& k) { return t < k.time; });
    const Keyframe& right = *next;
    const Keyframe& left = *(next - 1);
    switch (left.interpolation) {
    case KeyInterpolation::Step:
        return left.value;
    case KeyInterpolation::Linear:
    case KeyInterpolation::Smooth: {
        const double span = right.time - left.time;
        auto u = static_cast<float>(span > 0.0 ? (time - left.time) / span : 1.0);
        if (left.interpolation == KeyInterpolation::Smooth) {
            u = u * u * (3.0f - 2.0f * u);
        }
        return left.value + (right.value - left.value) * u;
    }
    }
    return left.value;
}

json TimelineSource::settingsToJson() const {
    json keys = json::array();
    for (const Keyframe& key : keys_) {
        keys.push_back(json{{"time", key.time},
                            {"value", static_cast<double>(key.value)},
                            {"interp", enumToString(kInterpNames, key.interpolation)}});
    }
    return json{{"keys", std::move(keys)},
                {"loopLength", loopLength_},
                {"mode", enumToString(kTimelineModeNames, mode_)}};
}

Result<void> TimelineSource::settingsFromJson(const json& j) {
    if (auto r = requireObject(j, "timeline"); !r) {
        return r;
    }
    std::vector<Keyframe> keys = keys_;
    double loopLength = loopLength_;
    TimelineMode mode = mode_;
    if (auto r = readEnum(j, "mode", kTimelineModeNames, mode); !r) { // ADR-900; absent = value
        return fail("timeline '{}': {}", name_, r.error().message);
    }
    if (const auto it = j.find("keys"); it != j.end()) {
        if (!it->is_array()) {
            return fail("timeline '{}': 'keys' must be an array", name_);
        }
        keys.clear();
        for (const auto& entry : *it) {
            if (!entry.is_object()) {
                return fail("timeline '{}': keys[{}] must be an object", name_, keys.size());
            }
            const auto time = entry.find("time");
            const auto value = entry.find("value");
            if (time == entry.end() || !time->is_number() || value == entry.end() || !value->is_number()) {
                return fail("timeline '{}': keys[{}] needs numeric 'time' and 'value'", name_, keys.size());
            }
            Keyframe key;
            key.time = time->get<double>();
            key.value = value->get<float>();
            if (auto r = readEnum(entry, "interp", kInterpNames, key.interpolation); !r) {
                return fail("timeline '{}': keys[{}]: {}", name_, keys.size(), r.error().message);
            }
            keys.push_back(key);
        }
    }
    if (auto r = readDouble(j, "loopLength", loopLength); !r) {
        return fail("timeline '{}': {}", name_, r.error().message);
    }
    if (loopLength < 0.0) {
        return fail("timeline '{}': 'loopLength' must be >= 0", name_);
    }
    keys_ = std::move(keys);
    sortKeys();
    loopLength_ = loopLength;
    mode_ = mode;
    return {};
}

std::vector<std::string> TimelineSource::outputs() const {
    return {"timeline." + name_};
}

// ============================================================================================
// ControlSource
// ============================================================================================

ControlSource::ControlSource(std::string name)
    : Source(std::move(name)) {}

void ControlSource::attach(SignalBus& bus, ParameterSet& /*params*/) {
    outputs_.resize(channels_.size(), kInvalidSignal);
    for (std::size_t i = 0; i < channels_.size(); ++i) {
        outputs_[i] = bus.declare("control." + channels_[i], 0.0f, 1.0f, events_[i]);
        bus.setEventKind(outputs_[i], events_[i]); // a signal already there may have been the other kind
    }
    needsAttach_ = false;
}

void ControlSource::detach(ParameterSet& /*params*/) {}

void ControlSource::update(SignalBus& bus, const SourceContext& /*context*/) {
    const std::size_t count = std::min(outputs_.size(), channels_.size());
    for (std::size_t i = 0; i < count; ++i) {
        if (outputs_[i] == kInvalidSignal) {
            continue;
        }
        if (events_[i]) {
            const bool fired = pending_[i] >= 0.0f;
            bus.setEvent(outputs_[i], fired, fired ? pending_[i] : 0.0f);
            pending_[i] = -1.0f;
        } else {
            bus.set(outputs_[i], pending_[i] >= 0.0f ? pending_[i] : values_[i]);
            pending_[i] = -1.0f;
        }
    }
}

void ControlSource::reset() {
    std::fill(pending_.begin(), pending_.end(), -1.0f);
}

bool ControlSource::addChannel(const std::string& channel, bool isEvent) {
    for (std::size_t i = 0; i < channels_.size(); ++i) {
        if (channels_[i] == channel) {
            return false;
        }
    }
    channels_.push_back(channel);
    events_.push_back(isEvent);
    values_.push_back(0.0f);
    rests_.push_back(0.0f);
    moved_.push_back(false);
    pending_.push_back(-1.0f);
    outputs_.push_back(kInvalidSignal);
    needsAttach_ = true;
    return true;
}

void ControlSource::setEventChannel(const std::string& channel, bool isEvent) {
    addChannel(channel, isEvent);
    for (std::size_t i = 0; i < channels_.size(); ++i) {
        if (channels_[i] == channel && events_[i] != isEvent) {
            events_[i] = isEvent;
            values_[i] = rests_[i];
            moved_[i] = false;
            needsAttach_ = true;
        }
    }
}

bool ControlSource::removeChannel(const std::string& channel) {
    const auto at = std::find(channels_.begin(), channels_.end(), channel);
    if (at == channels_.end()) {
        return false;
    }
    const auto i = static_cast<std::size_t>(at - channels_.begin());
    const auto erase = [i](auto& v) {
        if (i < v.size()) {
            v.erase(v.begin() + static_cast<std::ptrdiff_t>(i));
        }
    };
    erase(channels_);
    erase(events_);
    erase(values_);
    erase(rests_);
    erase(moved_);
    erase(pending_);
    erase(outputs_);
    return true;
}

bool ControlSource::hasChannel(const std::string& channel) const {
    return std::find(channels_.begin(), channels_.end(), channel) != channels_.end();
}

bool ControlSource::isEventChannel(const std::string& channel) const {
    for (std::size_t i = 0; i < channels_.size(); ++i) {
        if (channels_[i] == channel) {
            return events_[i];
        }
    }
    return false;
}

void ControlSource::set(const std::string& channel, float value) {
    addChannel(channel, false);
    for (std::size_t i = 0; i < channels_.size(); ++i) {
        if (channels_[i] == channel) {
            values_[i] = std::clamp(value, 0.0f, 1.0f);
            moved_[i] = true;
            return;
        }
    }
}

void ControlSource::setRest(const std::string& channel, float rest) {
    addChannel(channel, false);
    for (std::size_t i = 0; i < channels_.size(); ++i) {
        if (channels_[i] == channel && !events_[i]) {
            rests_[i] = std::clamp(rest, 0.0f, 1.0f);
            if (!moved_[i]) {
                values_[i] = rests_[i];
            }
            return;
        }
    }
}

float ControlSource::rest(const std::string& channel) const {
    for (std::size_t i = 0; i < channels_.size(); ++i) {
        if (channels_[i] == channel) {
            return rests_[i];
        }
    }
    return 0.0f;
}

void ControlSource::resetToRest() {
    for (std::size_t i = 0; i < channels_.size(); ++i) {
        if (!events_[i]) {
            values_[i] = rests_[i];
            moved_[i] = false;
        }
    }
}

void ControlSource::pulse(const std::string& channel, float strength) {
    addChannel(channel, true);
    for (std::size_t i = 0; i < channels_.size(); ++i) {
        if (channels_[i] == channel) {
            pending_[i] = std::clamp(strength, 0.0f, 1.0f);
            if (events_[i]) {
                values_[i] = pending_[i]; // for a meter; a held channel keeps the value it holds
            }
            return;
        }
    }
}

float ControlSource::value(const std::string& channel) const {
    for (std::size_t i = 0; i < channels_.size(); ++i) {
        if (channels_[i] == channel) {
            return values_[i];
        }
    }
    return 0.0f;
}

nlohmann::json ControlSource::settingsToJson() const {
    nlohmann::json channels = nlohmann::json::array();
    for (std::size_t i = 0; i < channels_.size(); ++i) {
        channels.push_back({{"name", channels_[i]}, {"event", static_cast<bool>(events_[i])}});
    }
    return nlohmann::json{{"channels", std::move(channels)}};
}

Result<void> ControlSource::settingsFromJson(const nlohmann::json& j) {
    if (!j.is_object()) {
        return fail("control source settings must be an object");
    }
    if (const auto it = j.find("channels"); it != j.end()) {
        if (!it->is_array()) {
            return fail("control source 'channels' must be an array");
        }
        for (const auto& entry : *it) {
            if (entry.is_string()) {
                addChannel(entry.get<std::string>(), false);
            } else if (entry.is_object() && entry.contains("name") && entry["name"].is_string()) {
                addChannel(entry["name"].get<std::string>(), entry.value("event", false));
            } else {
                return fail("control source channel entries must be strings or {name, event}");
            }
        }
    }
    return {};
}

std::vector<std::string> ControlSource::outputs() const {
    std::vector<std::string> names;
    names.reserve(channels_.size());
    for (const auto& c : channels_) {
        names.push_back("control." + c);
    }
    return names;
}

// ============================================================================================
// MacroSource
// ============================================================================================

MacroSource::MacroSource(std::string name)
    : Source(std::move(name)) {}

// Idempotent: knobs added since the last attach() get their signal and parameter here, existing
// ones are looked up again (declare/add return the existing objects).
void MacroSource::attach(SignalBus& bus, ParameterSet& params) {
    outputs_.resize(knobs_.size(), kInvalidSignal);
    params_.resize(knobs_.size(), nullptr);
    for (std::size_t i = 0; i < knobs_.size(); ++i) {
        outputs_[i] = bus.declare("macro." + knobs_[i], 0.0f, 1.0f);
        params_[i] = addFloat(params, "macros/" + knobs_[i], defaults_[i], 0.0f, 1.0f);
    }
}

void MacroSource::detach(ParameterSet& params) {
    for (auto*& param : params_) {
        removeParam(params, param);
    }
}

void MacroSource::update(SignalBus& bus, const SourceContext& /*context*/) {
    const std::size_t count = std::min(outputs_.size(), params_.size());
    for (std::size_t i = 0; i < count; ++i) {
        if (params_[i] != nullptr && outputs_[i] != kInvalidSignal) {
            bus.set(outputs_[i], params_[i]->value());
        }
    }
}

void MacroSource::addKnob(std::string knob, float defaultValue) {
    const auto clamped = std::clamp(defaultValue, 0.0f, 1.0f);
    for (std::size_t i = 0; i < knobs_.size(); ++i) {
        if (knobs_[i] == knob) {
            defaults_[i] = clamped;
            return;
        }
    }
    knobs_.push_back(std::move(knob));
    defaults_.push_back(clamped);
    // Keep the runtime vectors aligned; attach() fills the new slot.
    if (!outputs_.empty() || !params_.empty()) {
        outputs_.resize(knobs_.size(), kInvalidSignal);
        params_.resize(knobs_.size(), nullptr);
    }
}

bool MacroSource::removeKnob(const std::string& knob, params::ParameterSet& params) {
    const auto it = std::find(knobs_.begin(), knobs_.end(), knob);
    if (it == knobs_.end()) {
        return false;
    }
    const auto index = static_cast<std::size_t>(std::distance(knobs_.begin(), it));
    if (index < params_.size() && params_[index] != nullptr) {
        removeParam(params, params_[index]);
    }
    knobs_.erase(it);
    defaults_.erase(defaults_.begin() + static_cast<std::ptrdiff_t>(index));
    if (index < params_.size()) {
        params_.erase(params_.begin() + static_cast<std::ptrdiff_t>(index));
    }
    if (index < outputs_.size()) {
        outputs_.erase(outputs_.begin() + static_cast<std::ptrdiff_t>(index));
    }
    return true;
}

json MacroSource::settingsToJson() const {
    json knobs = json::array();
    for (std::size_t i = 0; i < knobs_.size(); ++i) {
        knobs.push_back(json{{"name", knobs_[i]}, {"default", static_cast<double>(defaults_[i])}});
    }
    return json{{"knobs", std::move(knobs)}};
}

Result<void> MacroSource::settingsFromJson(const json& j) {
    if (auto r = requireObject(j, "macro"); !r) {
        return r;
    }
    const auto it = j.find("knobs");
    if (it == j.end()) {
        return {};
    }
    if (!it->is_array()) {
        return fail("macro '{}': 'knobs' must be an array", name_);
    }
    std::vector<std::string> knobs;
    std::vector<float> defaults;
    for (const auto& entry : *it) {
        if (!entry.is_object()) {
            return fail("macro '{}': knobs[{}] must be an object", name_, knobs.size());
        }
        const auto knobName = entry.find("name");
        if (knobName == entry.end() || !knobName->is_string() || knobName->get<std::string>().empty()) {
            return fail("macro '{}': knobs[{}] needs a non-empty string 'name'", name_, knobs.size());
        }
        float defaultValue = 0.5f;
        if (const auto def = entry.find("default"); def != entry.end()) {
            if (!def->is_number()) {
                return fail("macro '{}': knobs[{}] 'default' must be a number", name_, knobs.size());
            }
            defaultValue = std::clamp(def->get<float>(), 0.0f, 1.0f);
        }
        if (std::find(knobs.begin(), knobs.end(), knobName->get<std::string>()) != knobs.end()) {
            return fail("macro '{}': duplicate knob '{}'", name_, knobName->get<std::string>());
        }
        knobs.push_back(knobName->get<std::string>());
        defaults.push_back(defaultValue);
    }
    knobs_ = std::move(knobs);
    defaults_ = std::move(defaults);
    // Runtime bindings no longer match; attach() again to rebuild them.
    outputs_.clear();
    params_.clear();
    return {};
}

std::vector<std::string> MacroSource::outputs() const {
    std::vector<std::string> names;
    names.reserve(knobs_.size());
    for (const std::string& knob : knobs_) {
        names.push_back("macro." + knob);
    }
    return names;
}

// ============================================================================================
// SourceRack
// ============================================================================================

Source& SourceRack::add(std::unique_ptr<Source> source) {
    const bool attached = bus_ != nullptr && params_ != nullptr;
    for (auto& existing : sources_) {
        if (existing->kind() == source->kind() && existing->name() == source->name()) {
            if (attached) {
                existing->detach(*params_);
            }
            existing = std::move(source);
            if (attached) {
                existing->attach(*bus_, *params_);
            }
            return *existing;
        }
    }
    sources_.push_back(std::move(source));
    if (attached) {
        sources_.back()->attach(*bus_, *params_);
    }
    return *sources_.back();
}

bool SourceRack::remove(const std::string& kind, const std::string& name) {
    const auto it = std::find_if(sources_.begin(), sources_.end(), [&](const std::unique_ptr<Source>& s) {
        return s->kind() == kind && s->name() == name;
    });
    if (it == sources_.end()) {
        return false;
    }
    if (params_ != nullptr) {
        (*it)->detach(*params_);
    }
    sources_.erase(it);
    return true;
}

Source* SourceRack::find(const std::string& kind, const std::string& name) {
    for (auto& source : sources_) {
        if (source->kind() == kind && source->name() == name) {
            return source.get();
        }
    }
    return nullptr;
}

void SourceRack::attach(SignalBus& bus, ParameterSet& params) {
    if (params_ != nullptr && params_ != &params) {
        // Moving to a different parameter set: drop the parameters registered in the old one.
        for (auto& source : sources_) {
            source->detach(*params_);
        }
    }
    bus_ = &bus;
    params_ = &params;
    for (auto& source : sources_) {
        source->attach(bus, params);
    }
}

void SourceRack::detachAll() {
    if (params_ != nullptr) {
        for (auto& source : sources_) {
            source->detach(*params_);
        }
    }
    bus_ = nullptr;
    params_ = nullptr;
}

void SourceRack::update(SignalBus& bus, const SourceContext& context) {
    if (params_ == nullptr) {
        return;
    }
    // ADR-900: publishers first, then the sources that read their events, so an envelope listed
    // before the event-mode timeline that triggers it still sees this frame's hit.
    for (auto& source : sources_) {
        if (!source->readsTriggers()) {
            source->update(bus, context);
        }
    }
    for (auto& source : sources_) {
        if (source->readsTriggers()) {
            source->update(bus, context);
        }
    }
}

void SourceRack::sample(SignalBus& bus, const SourceContext& context) const {
    if (params_ == nullptr) {
        return;
    }
    // In the order update() uses (ADR-900): a pure source that reads other signals (an interpret source,
    // ADR-1020) must sample after the publishers it reads, or a replay reads last step's values.
    for (const auto& source : sources_) {
        if (source->pureInTime() && !source->readsTriggers()) {
            source->sample(bus, context);
        }
    }
    for (const auto& source : sources_) {
        if (source->pureInTime() && source->readsTriggers()) {
            source->sample(bus, context);
        }
    }
}

void SourceRack::reset() {
    for (auto& source : sources_) {
        source->reset();
    }
}

// Drops every source (removing their parameters) but stays attached, so later add()s register.
void SourceRack::clear() {
    if (params_ != nullptr) {
        for (auto& source : sources_) {
            source->detach(*params_);
        }
    }
    sources_.clear();
}

json SourceRack::toJson() const {
    json array = json::array();
    for (const auto& source : sources_) {
        array.push_back(
            json{{"kind", source->kind()}, {"name", source->name()}, {"settings", source->settingsToJson()}});
    }
    return array;
}

Result<void> SourceRack::fromJson(const json& j) {
    if (!j.is_array()) {
        return fail("'sources' must be an array");
    }
    std::vector<std::unique_ptr<Source>> parsed;
    for (std::size_t i = 0; i < j.size(); ++i) {
        const json& entry = j[i];
        if (!entry.is_object()) {
            return fail("sources[{}] must be an object", i);
        }
        const auto kind = entry.find("kind");
        const auto name = entry.find("name");
        if (kind == entry.end() || !kind->is_string()) {
            return fail("sources[{}] needs a string 'kind'", i);
        }
        if (name == entry.end() || !name->is_string() || name->get<std::string>().empty()) {
            return fail("sources[{}] needs a non-empty string 'name'", i);
        }
        auto source = create(kind->get<std::string>(), name->get<std::string>());
        if (!source) {
            log::warn("sources[{}]: unknown source kind '{}' skipped", i, kind->get<std::string>());
            continue;
        }
        if (const auto settings = entry.find("settings"); settings != entry.end()) {
            if (auto r = source->settingsFromJson(*settings); !r) {
                return fail("sources[{}]: {}", i, r.error().message);
            }
        }
        // Later duplicates replace earlier ones, as add() does.
        const auto duplicate =
            std::find_if(parsed.begin(), parsed.end(), [&](const std::unique_ptr<Source>& s) {
                return s->kind() == source->kind() && s->name() == source->name();
            });
        if (duplicate != parsed.end()) {
            *duplicate = std::move(source);
        } else {
            parsed.push_back(std::move(source));
        }
    }
    clear();
    for (auto& source : parsed) {
        add(std::move(source));
    }
    return {};
}

std::unique_ptr<Source> SourceRack::create(const std::string& kind, const std::string& name) {
    if (kind == "lfo") {
        return std::make_unique<LfoSource>(name);
    }
    if (kind == "envelope") {
        return std::make_unique<EnvelopeSource>(name);
    }
    if (kind == "noise") {
        return std::make_unique<NoiseSource>(name);
    }
    if (kind == "random") {
        return std::make_unique<RandomSource>(name);
    }
    if (kind == "timeline") {
        return std::make_unique<TimelineSource>(name);
    }
    if (kind == "macro") {
        return std::make_unique<MacroSource>(name);
    }
    if (kind == "control") {
        return std::make_unique<ControlSource>(name);
    }
    if (kind == "beatgrid") {
        // ADR-1045: the author's bars and beats, and the events written on them.
        return std::make_unique<BeatGridSource>(name);
    }
    if (kind == "publish") {
        // ADR-1064: chosen parameters' final values as signals (effects modulating effects).
        return std::make_unique<PublishSource>(name);
    }
    if (kind == "signal") {
        // ADR-1602: a conditioned signal -- a route's chain over one or more inputs, published as signal.<name>.
        return std::make_unique<ConditionedSignalSource>(name);
    }
    if (kind == "interpret") {
        // ADR-1020: the Sonic Garden's Visual Interpreter; its mappings publish visual.<mapping>.
        return std::make_unique<sonic::InterpretSource>(name);
    }
    return nullptr;
}

} // namespace avgen::signals
