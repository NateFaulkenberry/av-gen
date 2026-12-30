#include "params/look_picker.hpp"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>

namespace avgen::params {

using nlohmann::json;

const char* lookSlotKindName(LookSlotKind kind) {
    switch (kind) {
    case LookSlotKind::Values: return "values";
    case LookSlotKind::Range: return "range";
    case LookSlotKind::Layers: break;
    }
    return "layers";
}

const char* lookStartName(LookStart start) {
    switch (start) {
    case LookStart::Beat: return "beat";
    case LookStart::Bar: return "bar";
    case LookStart::Now: break;
    }
    return "now";
}

namespace {

// Two times that are the same musical moment, on whatever grid they were counted.
constexpr double kSameMoment = 0.05;
// A change that waits for a beat or a bar which never comes (no tempo) comes in anyway.
constexpr double kLongestWait = 6.0;
constexpr double kEnergySeconds = 1.5;
constexpr std::size_t kRemembered = 24; // looks the difference is measured against

bool choosable(const LookOption& option) { return option.weight > 0.0f; }

// The slot's `n`-th different choice, as an option index (Layers, Values).
int choiceOption(const LookSlot& slot, std::size_t n) {
    for (std::size_t i = 0; i < slot.options.size(); ++i) {
        if (choosable(slot.options[i]) && n-- == 0) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int stepOf(const LookSlot& slot, float number) {
    const int steps = static_cast<int>(slot.choices());
    if (steps <= 1) {
        return 0;
    }
    const float at = slot.whole ? number - slot.min + 0.5f : (number - slot.min) / (slot.max - slot.min) * static_cast<float>(steps);
    return std::clamp(static_cast<int>(std::floor(at)), 0, steps - 1);
}

int keyOf(const LookSlot& slot, const LookValue& value) {
    if (value.empty()) {
        return -1;
    }
    return slot.kind == LookSlotKind::Range ? stepOf(slot, *value.number) : value.option;
}

std::vector<int> keyOf(const LookPickerSpec& spec, const Look& look) {
    std::vector<int> key(spec.slots.size(), -1);
    for (std::size_t s = 0; s < key.size() && s < look.size(); ++s) {
        key[s] = keyOf(spec.slots[s], look[s]);
    }
    return key;
}

// Random numbers by counting: the same seed, pick and position give the same number on any machine.
class Draws {
public:
    Draws(std::uint64_t seed, std::uint64_t pick) : state_(mixed(seed ^ mixed(pick + 0x9e3779b97f4a7c15ull))) {}
    [[nodiscard]] double next() { return static_cast<double>(mixed(state_ + ++count_ * 0x9e3779b97f4a7c15ull) >> 11u) * 0x1.0p-53; }
    [[nodiscard]] std::uint64_t below(std::uint64_t n) {
        return std::min(static_cast<std::uint64_t>(next() * static_cast<double>(n)), n - 1);
    }

private:
    static std::uint64_t mixed(std::uint64_t z) {
        z = (z ^ (z >> 30u)) * 0xbf58476d1ce4e5b9ull;
        z = (z ^ (z >> 27u)) * 0x94d049bb133111ebull;
        return z ^ (z >> 31u);
    }
    std::uint64_t state_;
    std::uint64_t count_ = 0;
};

LookValue valueAt(const LookSlot& slot, std::size_t choice, double within) {
    LookValue v;
    if (slot.kind != LookSlotKind::Range) {
        v.option = choiceOption(slot, choice);
        return v;
    }
    if (slot.whole) {
        v.number = slot.min + static_cast<float>(choice);
        return v;
    }
    const auto steps = static_cast<double>(slot.choices());
    // Kept off the step's edges, so that a number written to a file and read back is still in its step.
    const double at = (static_cast<double>(choice) + 0.02 + within * 0.96) / steps;
    v.number = static_cast<float>(std::lerp(static_cast<double>(slot.min), static_cast<double>(slot.max), at));
    return v;
}

const LookOption* optionOf(const LookSlot& slot, const LookValue& value) {
    return value.option >= 0 && static_cast<std::size_t>(value.option) < slot.options.size()
               ? &slot.options[static_cast<std::size_t>(value.option)]
               : nullptr;
}

} // namespace

std::size_t LookSlot::choices() const {
    if (kind == LookSlotKind::Range) {
        if (!(max > min)) {
            return 1;
        }
        return whole ? static_cast<std::size_t>(std::lround(max - min)) + 1 : static_cast<std::size_t>(std::max(steps, 1));
    }
    return static_cast<std::size_t>(std::count_if(options.begin(), options.end(), choosable));
}

int LookSlot::optionNamed(std::string_view wanted) const {
    for (std::size_t i = 0; i < options.size(); ++i) {
        if (options[i].name == wanted) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

int LookPickerSpec::slotNamed(std::string_view wanted) const {
    for (std::size_t i = 0; i < slots.size(); ++i) {
        if (slots[i].name == wanted) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

// ---- how alike --------------------------------------------------------------------------------------------------------

float lookDistance(const LookPickerSpec& spec, const Look& a, const Look& b, const std::vector<bool>& skip) {
    float sum = 0.0f;
    float weights = 0.0f;
    for (std::size_t s = 0; s < spec.slots.size() && s < a.size() && s < b.size(); ++s) {
        const LookSlot& slot = spec.slots[s];
        if ((s < skip.size() && skip[s]) || a[s].empty() || b[s].empty() || slot.weight <= 0.0f) {
            continue;
        }
        float d = 0.0f;
        if (slot.kind == LookSlotKind::Range) {
            d = slot.max > slot.min ? std::min(std::abs(*a[s].number - *b[s].number) / (slot.max - slot.min), 1.0f) : 0.0f;
        } else if (a[s].option != b[s].option) {
            const LookOption* x = optionOf(slot, a[s]);
            const LookOption* y = optionOf(slot, b[s]);
            d = x != nullptr && y != nullptr && !x->family.empty() && x->family == y->family ? 0.5f : 1.0f;
        }
        sum += d * slot.weight;
        weights += slot.weight;
    }
    return weights > 0.0f ? sum / weights : 0.0f;
}

bool sameLook(const LookPickerSpec& spec, const Look& a, const Look& b) { return keyOf(spec, a) == keyOf(spec, b); }

// ---- choosing ---------------------------------------------------------------------------------------------------------

std::optional<LookChoice> chooseLook(const LookPickerSpec& spec, const LookMemory& memory, const Look& current,
                                     const std::vector<bool>& locked, std::optional<float> energy) {
    // Where every slot stands; what is locked stays there.
    Look base(spec.slots.size());
    std::vector<bool> fixed(spec.slots.size(), false);
    std::vector<std::size_t> choices(spec.slots.size(), 1);
    std::uint64_t space = 1;
    constexpr std::uint64_t kHuge = 1ull << 52u;
    for (std::size_t s = 0; s < spec.slots.size(); ++s) {
        const LookSlot& slot = spec.slots[s];
        base[s] = s < current.size() && !current[s].empty() ? current[s] : valueAt(slot, 0, 0.5);
        choices[s] = slot.choices();
        fixed[s] = (s < locked.size() && locked[s]) || choices[s] == 0;
        if (!fixed[s]) {
            space = space >= kHuge / choices[s] ? kHuge : space * choices[s];
        }
    }
    if (space <= 1) {
        const bool fresh = current.empty(); // the very first look, with nothing to choose between
        return fresh && !spec.slots.empty() ? std::optional(LookChoice{.look = base}) : std::nullopt;
    }
    const auto reachable = [&](const std::vector<int>& key) {
        for (std::size_t s = 0; s < key.size(); ++s) {
            const LookSlot& slot = spec.slots[s];
            if (fixed[s] ? key[s] != keyOf(slot, base[s])
                         : key[s] < 0 || (slot.kind != LookSlotKind::Range && !choosable(slot.options[static_cast<std::size_t>(key[s])]))) {
                return false;
            }
        }
        return true;
    };
    LookChoice out;
    // The looks that may not come: the last `noRepeat`, as far as the unlocked slots can make them at all.
    std::set<std::vector<int>> barred;
    const auto bar = [&](std::size_t howMany, std::uint64_t atMost) {
        barred.clear();
        for (std::size_t i = 0; i < memory.looks.size() && i < howMany && barred.size() < atMost; ++i) {
            const std::vector<int> key = keyOf(spec, memory.looks[memory.looks.size() - 1 - i]);
            if (reachable(key)) {
                barred.insert(key);
            }
        }
    };
    bar(static_cast<std::size_t>(std::max(spec.noRepeat, 1)), kHuge);
    if (barred.size() >= space) {
        // Every look there is was among them. The half seen most lately stays barred, so what comes is never the one
        // that shows, and the order is not the same round and round.
        out.allUsed = true;
        bar(memory.looks.size(), std::max<std::uint64_t>(space / 2, 1));
    }

    Draws draws(spec.seed, memory.picks);
    const float bias = energy ? std::clamp(spec.energyBias, 0.0f, 1.0f) : 0.0f;
    const auto drawChoice = [&](const LookSlot& slot) -> LookValue {
        if (slot.kind == LookSlotKind::Range) {
            const std::uint64_t n = draws.below(slot.choices());
            return valueAt(slot, n, draws.next());
        }
        const auto chance = [&](const LookOption& o) -> double {
            if (!choosable(o)) {
                return 0.0;
            }
            if (!o.energy || bias <= 0.0f) {
                return static_cast<double>(o.weight);
            }
            const double off = static_cast<double>(*o.energy - *energy) / 0.25;
            const auto b = static_cast<double>(bias);
            return static_cast<double>(o.weight) * (1.0 - b + b * std::exp(-off * off));
        };
        double total = 0.0;
        for (const LookOption& o : slot.options) {
            total += chance(o);
        }
        LookValue v;
        double at = draws.next() * total;
        for (std::size_t i = 0; i < slot.options.size(); ++i) {
            const double c = chance(slot.options[i]);
            if (c <= 0.0) {
                continue;
            }
            v.option = static_cast<int>(i);
            at -= c;
            if (at < 0.0) {
                break;
            }
        }
        return v;
    };
    std::vector<Look> candidates;
    const int wanted = std::max(spec.candidates, 1);
    for (int k = 0; k < wanted; ++k) {
        Look look = base;
        for (std::size_t s = 0; s < look.size(); ++s) {
            if (!fixed[s]) {
                look[s] = drawChoice(spec.slots[s]);
            }
        }
        if (barred.contains(keyOf(spec, look))) {
            ++out.refused;
        } else {
            candidates.push_back(std::move(look));
        }
    }
    if (candidates.empty()) {
        // Gone through one by one from a drawn place. Fewer than `space` are barred, so within barred + 1 steps one is not:
        // that is the guarantee.
        out.searched = true;
        const std::uint64_t from = draws.below(space);
        for (std::uint64_t i = 0; i < space && candidates.size() < static_cast<std::size_t>(wanted) &&
                                  i <= barred.size() + static_cast<std::uint64_t>(wanted);
             ++i) {
            std::uint64_t at = (from + i) % space;
            Look look = base;
            for (std::size_t s = 0; s < look.size(); ++s) {
                if (!fixed[s]) {
                    look[s] = valueAt(spec.slots[s], at % choices[s], draws.next());
                    at /= choices[s];
                }
            }
            if (!barred.contains(keyOf(spec, look))) {
                candidates.push_back(std::move(look));
            }
        }
    }

    // How often each option was in the remembered looks.
    std::vector<std::vector<float>> used(spec.slots.size());
    for (std::size_t s = 0; s < used.size(); ++s) {
        used[s].assign(spec.slots[s].options.size(), 0.0f);
        for (const Look& look : memory.looks) {
            if (s < look.size() && look[s].option >= 0 && static_cast<std::size_t>(look[s].option) < used[s].size()) {
                used[s][static_cast<std::size_t>(look[s].option)] += 1.0f / static_cast<float>(memory.looks.size());
            }
        }
    }
    const auto score = [&](const Look& look) {
        // How near it is to what was shown, the latest counting most.
        double near = 0.0;
        double weights = 0.0;
        double weight = 1.0;
        for (std::size_t i = 0; i < memory.looks.size() && i < kRemembered; ++i, weight *= 0.85) {
            const double alike = 1.0 - static_cast<double>(lookDistance(spec, look, memory.looks[memory.looks.size() - 1 - i], fixed));
            near += weight * alike * alike;
            weights += weight;
        }
        double total = weights > 0.0 ? -near / weights : 0.0;
        // Slot by slot: the option or family that shows now, an option used often, one far from the energy now.
        double slots = 0.0;
        double against = 0.0;
        for (std::size_t s = 0; s < look.size(); ++s) {
            const LookOption* o = fixed[s] ? nullptr : optionOf(spec.slots[s], look[s]);
            if (o == nullptr) {
                continue;
            }
            const auto w = static_cast<double>(spec.slots[s].weight);
            slots += w;
            if (choices[s] > 1 && s < current.size()) {
                const LookOption* now = optionOf(spec.slots[s], current[s]);
                if (now == o) {
                    against += 0.5 * w;
                } else if (now != nullptr && !o->family.empty() && o->family == now->family) {
                    against += 0.25 * w;
                }
            }
            against += 0.4 * w * static_cast<double>(used[s][static_cast<std::size_t>(look[s].option)]);
            if (o->energy && bias > 0.0f) {
                against += 1.2 * w * static_cast<double>(bias * std::abs(*o->energy - *energy));
            }
        }
        return slots > 0.0 ? total - against / slots : total;
    };
    std::size_t best = 0;
    double bestScore = -std::numeric_limits<double>::infinity();
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        const double s = score(candidates[i]);
        if (s > bestScore) {
            bestScore = s;
            best = i;
        }
    }
    out.look = std::move(candidates[best]);
    return out;
}

// ---- memory -----------------------------------------------------------------------------------------------------------

std::string LookPickerSpec::freeFavouriteName() const {
    for (std::size_t n = favourites.size() + 1;; ++n) {
        std::string free = fmt::format("Look {}", n);
        if (std::none_of(favourites.begin(), favourites.end(), [&](const LookFavourite& f) { return f.name == free; })) {
            return free;
        }
    }
}

void LookMemory::add(const Look& look) {
    looks.push_back(look);
    if (looks.size() > kMaxLookMemory) {
        looks.erase(looks.begin(), looks.end() - static_cast<std::ptrdiff_t>(kMaxLookMemory));
    }
}

json LookMemory::toJson(const LookPickerSpec& spec) const {
    json list = json::array();
    for (const Look& look : looks) {
        list.push_back(spec.lookToJson(look));
    }
    return {{"picks", picks}, {"looks", std::move(list)}};
}

LookMemory LookMemory::fromJson(const LookPickerSpec& spec, const json& j) {
    LookMemory memory;
    if (!j.is_object()) {
        return memory;
    }
    if (j.contains("picks") && j["picks"].is_number_unsigned()) {
        memory.picks = j["picks"].get<std::uint64_t>();
    }
    if (j.contains("looks") && j["looks"].is_array()) {
        for (const json& look : j["looks"]) {
            Look read = spec.lookFromJson(look);
            if (std::any_of(read.begin(), read.end(), [](const LookValue& v) { return !v.empty(); })) {
                memory.add(read);
            }
        }
    }
    return memory;
}

// ---- showing ----------------------------------------------------------------------------------------------------------

LookMix mixOf(const LookPickerSpec& spec, const Look& look) {
    LookMix mix(spec.slots.size());
    for (std::size_t s = 0; s < mix.size(); ++s) {
        const LookSlot& slot = spec.slots[s];
        const LookValue value = s < look.size() ? look[s] : LookValue{};
        if (slot.kind == LookSlotKind::Layers) {
            mix[s].assign(slot.options.size(), 0.0f);
            if (optionOf(slot, value) != nullptr) {
                mix[s][static_cast<std::size_t>(value.option)] = 1.0f;
            }
        } else if (slot.kind == LookSlotKind::Values) {
            if (const LookOption* o = optionOf(slot, value)) {
                mix[s] = o->value;
            }
        } else if (value.number) {
            mix[s] = {*value.number};
        }
    }
    return mix;
}

LookMix blendMix(const LookPickerSpec& spec, const LookMix& from, const Look& look, float progress) {
    LookMix mix = mixOf(spec, look);
    for (std::size_t s = 0; s < mix.size() && s < from.size(); ++s) {
        const LookSlot& slot = spec.slots[s];
        if (s >= look.size() || look[s].empty()) {
            mix[s] = from[s];
            continue;
        }
        const bool cut = slot.kind == LookSlotKind::Values ? !slot.blend : slot.kind == LookSlotKind::Range && slot.whole;
        if (cut || progress >= 1.0f || from[s].size() != mix[s].size()) {
            continue;
        }
        for (std::size_t c = 0; c < mix[s].size(); ++c) {
            mix[s][c] = from[s][c] + (mix[s][c] - from[s][c]) * progress;
        }
    }
    return mix;
}

float easeLook(double sinceStart, float transition) {
    if (!(transition > 0.0f) || sinceStart >= static_cast<double>(transition)) {
        return 1.0f;
    }
    const auto x = static_cast<float>(std::max(sinceStart, 0.0) / static_cast<double>(transition));
    return x * x * (3.0f - 2.0f * x);
}

std::vector<float> layerOpacities(const std::vector<float>& shares, const std::vector<int>& order, const std::vector<bool>& background) {
    std::vector<float> out(shares.size(), 0.0f);
    float total = 0.0f;
    float backgrounds = 0.0f;
    for (std::size_t i = 0; i < shares.size(); ++i) {
        total += shares[i];
        backgrounds += background[i] ? shares[i] : 0.0f;
    }
    // A background layer covers what is under it: of its own share, those of the ones under it, and what is no
    // background layer's. The lowest that shows covers everything.
    const float others = std::max(total - backgrounds, 0.0f);
    for (std::size_t i = 0; i < shares.size(); ++i) {
        if (!background[i]) {
            out[i] = std::clamp(shares[i], 0.0f, 1.0f);
            continue;
        }
        if (shares[i] <= 0.0f) {
            continue;
        }
        float under = others;
        for (std::size_t j = 0; j < shares.size(); ++j) {
            under += background[j] && j != i && order[j] < order[i] ? shares[j] : 0.0f;
        }
        out[i] = under > 1e-6f ? std::clamp(shares[i] / (shares[i] + under), 0.0f, 1.0f) : 1.0f;
    }
    return out;
}

// ---- the sequence -----------------------------------------------------------------------------------------------------

void LookSequence::begin(const LookPickerSpec& spec, LookMemory memory, const Look& start, double time) {
    *this = LookSequence{};
    memory_ = std::move(memory);
    // A look that leaves slots open is filled up; none at all is picked.
    if (start.empty() || std::all_of(start.begin(), start.end(), [](const LookValue& v) { return v.empty(); })) {
        if (auto first = chooseLook(spec, memory_, {}, {}, std::nullopt)) {
            current_ = std::move(first->look);
            refused_ += static_cast<std::uint64_t>(first->refused);
        }
        ++memory_.picks;
    } else {
        current_ = start;
        current_.resize(spec.slots.size());
        for (std::size_t s = 0; s < current_.size(); ++s) {
            if (current_[s].empty() && spec.slots[s].choices() > 0) {
                current_[s] = valueAt(spec.slots[s], 0, 0.5);
            }
        }
    }
    if (!current_.empty() && (memory_.looks.empty() || !sameLook(spec, memory_.looks.back(), current_))) {
        memory_.add(current_);
    }
    lastChange_ = time;
}

void LookSequence::show(const LookPickerSpec& spec, const Look& look, double time) {
    current_.resize(spec.slots.size());
    for (std::size_t s = 0; s < current_.size() && s < look.size(); ++s) {
        if (!look[s].empty()) {
            current_[s] = look[s];
        }
    }
    memory_.add(current_);
    lastChange_ = time;
    bars_ = 0;
    pendingSince_.reset();
    pendingLook_.reset();
    byHand_ = false;
}

void LookSequence::forget() {
    memory_.looks.clear();
    if (!current_.empty()) {
        memory_.add(current_);
    }
}

std::optional<LookChange> LookSequence::step(const LookPickerSpec& spec, const LookInputs& in) {
    if (in.energy && std::isfinite(*in.energy)) {
        const auto keep = static_cast<float>(std::exp(-std::max(in.dt, 0.0) / kEnergySeconds));
        energy_ = energy_ ? *in.energy + (*energy_ - *in.energy) * keep : *in.energy;
    } else {
        energy_.reset();
    }
    bars_ += in.bar ? 1 : 0;
    const double shown = in.time - lastChange_;
    bool asked = false;
    if (in.go || in.next) {
        pendingLook_ = in.go; // the later wish wins
        asked = true;
    } else if (!in.hold && !pendingLook_ && shown + kSameMoment >= static_cast<double>(in.minHold)) {
        asked = in.triggered || (spec.every > 0.0f && shown + 1e-6 >= static_cast<double>(spec.every)) || (spec.everyBars > 0 && bars_ >= spec.everyBars);
    }
    if (in.hold && !asked && pendingSince_ && !byHand_) {
        pendingSince_.reset(); // a change of its own that was waiting for its beat does not come once held
    }
    if (asked) {
        byHand_ = in.go || in.next;
        if (!pendingSince_) {
            pendingSince_ = in.time;
        }
    }
    if (!pendingSince_) {
        return std::nullopt;
    }
    const bool now = spec.startOn == LookStart::Now || (spec.startOn == LookStart::Beat ? in.beat || in.bar : in.bar) ||
                     in.time - *pendingSince_ >= kLongestWait;
    if (!now) {
        return std::nullopt;
    }
    LookChange change;
    change.at = in.time;
    change.transition = std::max(in.transition, 0.0f);
    if (pendingLook_) {
        change.look = *pendingLook_;
        for (std::size_t s = 0; s < change.look.size() && s < in.locked.size(); ++s) {
            if (in.locked[s]) {
                change.look[s] = LookValue{};
            }
        }
    } else {
        auto choice = chooseLook(spec, memory_, current_, in.locked, energy_);
        ++memory_.picks;
        if (!choice) {
            pendingSince_.reset();
            lastChange_ = in.time; // everything is locked: the next chance is a hold away
            bars_ = 0;
            return std::nullopt;
        }
        refused_ += static_cast<std::uint64_t>(choice->refused);
        change.look = std::move(choice->look);
    }
    show(spec, change.look, in.time);
    change.look = current_;
    return change;
}

// ---- the signals ------------------------------------------------------------------------------------------------------

void LookEars::listen(const LookPickerSpec& spec, const signals::SignalBus& bus, LookInputs& in, const std::vector<bool>& heard) {
    if (busSize_ != bus.size() || ids_.size() != spec.triggers.size()) {
        busSize_ = bus.size();
        ids_.clear();
        for (const LookTrigger& t : spec.triggers) {
            ids_.push_back(bus.find(t.signal));
        }
        last_.resize(ids_.size());
        energy_ = spec.energySignal.empty() ? std::nullopt : bus.find(spec.energySignal);
        beat_ = bus.find("beat.pulse");
        bar_ = bus.find("beat.bar");
    }
    in.triggered = false;
    for (std::size_t i = 0; i < ids_.size(); ++i) {
        if (!ids_[i]) {
            continue;
        }
        const float level = bus.value(*ids_[i]);
        bool fires = false;
        if (bus.info(*ids_[i]).isEvent) {
            fires = bus.event(*ids_[i]) && level >= spec.triggers[i].threshold;
        } else {
            fires = last_[i] && *last_[i] < spec.triggers[i].threshold && level >= spec.triggers[i].threshold;
            last_[i] = level;
        }
        in.triggered = in.triggered || (fires && (i >= heard.size() || heard[i]));
    }
    in.energy = energy_ ? std::optional(bus.value(*energy_)) : std::nullopt;
    in.beat = beat_ && bus.event(*beat_);
    in.bar = false;
    if (bar_) {
        const float phase = bus.value(*bar_);
        in.bar = lastBar_ && phase < *lastBar_ - 0.5f;
        lastBar_ = phase;
    }
}

// ---- JSON -------------------------------------------------------------------------------------------------------------

json LookPickerSpec::lookToJson(const Look& look) const {
    json out = json::object();
    for (std::size_t s = 0; s < slots.size() && s < look.size(); ++s) {
        if (look[s].number) {
            out[slots[s].name] = *look[s].number;
        } else if (const LookOption* o = optionOf(slots[s], look[s])) {
            out[slots[s].name] = o->name;
        }
    }
    return out;
}

Look LookPickerSpec::lookFromJson(const json& j, std::vector<std::string>* unknown) const {
    Look look(slots.size());
    if (!j.is_object()) {
        return look;
    }
    const auto complain = [&](std::string what) {
        if (unknown != nullptr) {
            unknown->push_back(std::move(what));
        }
    };
    for (const auto& [key, value] : j.items()) {
        const int at = slotNamed(key);
        if (at < 0) {
            complain(key);
            continue;
        }
        const LookSlot& slot = slots[static_cast<std::size_t>(at)];
        LookValue& into = look[static_cast<std::size_t>(at)];
        if (slot.kind == LookSlotKind::Range) {
            if (value.is_number() && std::isfinite(value.get<float>())) {
                const float v = std::clamp(value.get<float>(), slot.min, slot.max);
                into.number = slot.whole ? std::round(v) : v;
            } else {
                complain(key);
            }
        } else if (value.is_string()) {
            into.option = slot.optionNamed(value.get<std::string>());
            if (into.option < 0) {
                complain(key + ": " + value.get<std::string>());
            }
        } else {
            complain(key);
        }
    }
    return look;
}

json LookPickerSpec::toJson() const {
    json j{{"name", name}, {"seed", seed}, {"candidates", candidates}, {"noRepeat", noRepeat}, {"transition", transition},
           {"minHold", minHold}, {"startOn", lookStartName(startOn)}, {"hold", hold}, {"keepMemory", keepMemory}};
    json list = json::array();
    for (const LookTrigger& t : triggers) {
        list.push_back({{"signal", t.signal}, {"threshold", t.threshold}});
    }
    j["triggers"] = std::move(list);
    if (every > 0.0f) {
        j["every"] = every;
    }
    if (everyBars > 0) {
        j["everyBars"] = everyBars;
    }
    if (!energySignal.empty()) {
        j["energy"] = {{"signal", energySignal}, {"bias", energyBias}};
    }
    json out = json::array();
    for (const LookSlot& slot : slots) {
        json s{{"name", slot.name}, {"kind", lookSlotKindName(slot.kind)}, {"weight", slot.weight}, {"locked", slot.locked}};
        if (slot.kind != LookSlotKind::Layers) {
            s["parameter"] = slot.parameter;
        }
        if (slot.kind == LookSlotKind::Range) {
            s["min"] = slot.min;
            s["max"] = slot.max;
            s["steps"] = slot.steps;
            s["whole"] = slot.whole;
        } else {
            if (slot.kind == LookSlotKind::Values) {
                s["blend"] = slot.blend;
            }
            json options = json::array();
            for (const LookOption& o : slot.options) {
                json e{{"name", o.name}, {"weight", o.weight}};
                if (!o.layer.empty()) {
                    e["layer"] = o.layer;
                }
                if (slot.kind == LookSlotKind::Values) {
                    e["value"] = o.value.size() == 1 ? json(o.value.front()) : json(o.value);
                }
                if (!o.family.empty()) {
                    e["family"] = o.family;
                }
                if (o.energy) {
                    e["energy"] = *o.energy;
                }
                options.push_back(std::move(e));
            }
            s["options"] = std::move(options);
        }
        out.push_back(std::move(s));
    }
    j["slots"] = std::move(out);
    if (!start.empty()) {
        j["start"] = lookToJson(start);
    }
    if (!favourites.empty()) {
        json f = json::array();
        for (const LookFavourite& favourite : favourites) {
            f.push_back({{"name", favourite.name}, {"look", lookToJson(favourite.look)}});
        }
        j["favourites"] = std::move(f);
    }
    return j;
}

namespace {

// Reads one object's fields, saying which field of what is wrong.
struct Fields {
    const json& j;
    std::string where;
    std::string problem;

    void wrong(std::string_view key, std::string_view what) {
        if (problem.empty()) {
            problem = fmt::format("{}: '{}' {}", where, key, what);
        }
    }
    void known(std::initializer_list<std::string_view> keys) {
        for (const auto& [key, value] : j.items()) {
            if (std::find(keys.begin(), keys.end(), key) == keys.end()) {
                wrong(key, "is not a field here");
            }
        }
    }
    template <typename T>
    void number(std::string_view key, T& into, double lo, double hi) {
        const auto it = j.find(key);
        if (it == j.end()) {
            return;
        }
        if (!it->is_number() || !std::isfinite(it->template get<double>()) || it->template get<double>() < lo ||
            it->template get<double>() > hi || (std::is_integral_v<T> && !it->is_number_integer())) {
            wrong(key, fmt::format("must be a{} from {:g} to {:g}", std::is_integral_v<T> ? " whole number" : " number", lo, hi));
            return;
        }
        into = it->template get<T>();
    }
    void flag(std::string_view key, bool& into) {
        if (const auto it = j.find(key); it != j.end()) {
            if (it->is_boolean()) {
                into = it->get<bool>();
            } else {
                wrong(key, "must be true or false");
            }
        }
    }
    void text(std::string_view key, std::string& into) {
        if (const auto it = j.find(key); it != j.end()) {
            if (it->is_string()) {
                into = it->get<std::string>();
            } else {
                wrong(key, "must be text");
            }
        }
    }
    void named(std::string& into) {
        text("name", into);
        if (problem.empty() && (into.empty() || into.size() > kMaxLookName ||
                                into.find_first_of("/\\\n\r\t\x1f\"") != std::string::npos || into.front() == ' ' || into.back() == ' ')) {
            wrong("name", fmt::format("must be 1 to {} characters, with no slash, quote or line break", kMaxLookName));
        }
    }
};

Result<LookSlot> slotFrom(const json& j, const std::string& where) {
    if (!j.is_object()) {
        return fail("{} must be an object", where);
    }
    LookSlot slot;
    Fields f{j, where, {}};
    f.known({"name", "kind", "parameter", "weight", "locked", "blend", "options", "min", "max", "steps", "whole"});
    f.named(slot.name);
    f.where = fmt::format("slot '{}'", slot.name);
    std::string kind = "layers";
    f.text("kind", kind);
    if (kind == "values") {
        slot.kind = LookSlotKind::Values;
    } else if (kind == "range") {
        slot.kind = LookSlotKind::Range;
    } else if (kind != "layers") {
        f.wrong("kind", "must be layers, values or range");
    }
    f.text("parameter", slot.parameter);
    f.number("weight", slot.weight, 0.0, 100.0);
    f.flag("locked", slot.locked);
    f.flag("blend", slot.blend);
    if (slot.kind == LookSlotKind::Layers ? !slot.parameter.empty() : slot.parameter.empty()) {
        f.wrong("parameter", slot.kind == LookSlotKind::Layers ? "is not for a layers slot: its options name layers" : "must name a parameter");
    }
    if (slot.kind == LookSlotKind::Range) {
        f.number("min", slot.min, -1e6, 1e6);
        f.number("max", slot.max, -1e6, 1e6);
        f.number("steps", slot.steps, 1, 256);
        f.flag("whole", slot.whole);
        if (!(slot.max > slot.min)) {
            f.wrong("max", "must be more than 'min'");
        } else if (slot.whole && (slot.max - slot.min > 256.0f || slot.min != std::round(slot.min) || slot.max != std::round(slot.max))) {
            f.wrong("whole", "needs a whole 'min' and 'max' at most 256 apart");
        }
        if (j.contains("options")) {
            f.wrong("options", "is not for a range slot");
        }
        return f.problem.empty() ? Result<LookSlot>(std::move(slot)) : fail("{}", f.problem);
    }
    const auto options = j.find("options");
    if (options == j.end() || !options->is_array() || options->empty() || options->size() > kMaxLookOptions) {
        f.wrong("options", fmt::format("must be a list of 1 to {}", kMaxLookOptions));
        return fail("{}", f.problem);
    }
    std::size_t components = 0;
    for (const json& o : *options) {
        if (!o.is_object()) {
            return fail("slot '{}': every option must be an object", slot.name);
        }
        LookOption option;
        Fields of{o, fmt::format("slot '{}', option {}", slot.name, slot.options.size() + 1), {}};
        of.known({"name", "layer", "value", "weight", "family", "energy"});
        of.text("layer", option.layer);
        if (slot.kind == LookSlotKind::Layers) {
            if (o.contains("value")) {
                of.wrong("value", "is not for a layers slot");
            }
            if (!o.contains("name") && !option.layer.empty()) {
                option.name = option.layer.substr(0, kMaxLookName);
            } else {
                of.named(option.name);
            }
        } else {
            if (o.contains("layer")) {
                of.wrong("layer", "is for a layers slot");
            }
            const json value = o.contains("value") ? (o["value"].is_array() ? o["value"] : json::array({o["value"]})) : json::array();
            for (const json& c : value) {
                if (c.is_boolean()) {
                    option.value.push_back(c.get<bool>() ? 1.0f : 0.0f);
                } else if (c.is_number() && std::isfinite(c.get<float>())) {
                    option.value.push_back(c.get<float>());
                } else {
                    of.wrong("value", "must be a number, true or false, or a list of numbers");
                }
            }
            if (option.value.empty() || option.value.size() > 4 || (components != 0 && option.value.size() != components)) {
                of.wrong("value", "must have one number per component of the parameter, the same in every option");
            }
            components = option.value.size();
            if (!o.contains("name") && of.problem.empty()) {
                for (const float v : option.value) {
                    option.name += (option.name.empty() ? "" : " ") + fmt::format("{:g}", v);
                }
            } else {
                of.named(option.name);
            }
        }
        of.number("weight", option.weight, 0.0, 1000.0);
        of.text("family", option.family);
        if (option.family.size() > kMaxLookName) {
            of.wrong("family", fmt::format("must be at most {} characters", kMaxLookName));
        }
        if (o.contains("energy")) {
            float energy = 0.0f;
            of.number("energy", energy, 0.0, 1.0);
            option.energy = energy;
        }
        if (slot.optionNamed(option.name) >= 0) {
            of.wrong("name", fmt::format("'{}' is another option's too", option.name));
        }
        if (!of.problem.empty()) {
            return fail("{}", of.problem);
        }
        slot.options.push_back(std::move(option));
    }
    if (slot.choices() == 0) {
        f.wrong("options", "must have one with a weight above 0");
    }
    return f.problem.empty() ? Result<LookSlot>(std::move(slot)) : fail("{}", f.problem);
}

} // namespace

Result<LookPickerSpec> LookPickerSpec::fromJson(const json& j) {
    if (!j.is_object()) {
        return fail("a look picker must be an object");
    }
    LookPickerSpec spec;
    Fields f{j, "look picker", {}};
    f.known({"name", "seed", "candidates", "noRepeat", "transition", "minHold", "startOn", "triggers", "every", "everyBars", "energy",
             "hold", "keepMemory", "slots", "start", "favourites"});
    f.named(spec.name);
    f.where = fmt::format("look picker '{}'", spec.name);
    f.number("seed", spec.seed, 0, 9007199254740991.0);
    f.number("candidates", spec.candidates, 1, 64);
    f.number("noRepeat", spec.noRepeat, 1, static_cast<double>(kMaxLookMemory));
    f.number("transition", spec.transition, 0.0, 60.0);
    f.number("minHold", spec.minHold, 0.0, 3600.0);
    f.number("every", spec.every, 0.0, 3600.0);
    f.number("everyBars", spec.everyBars, 0, 1024);
    f.flag("hold", spec.hold);
    f.flag("keepMemory", spec.keepMemory);
    std::string startOn = "now";
    f.text("startOn", startOn);
    if (startOn == "beat") {
        spec.startOn = LookStart::Beat;
    } else if (startOn == "bar") {
        spec.startOn = LookStart::Bar;
    } else if (startOn != "now") {
        f.wrong("startOn", "must be now, beat or bar");
    }
    if (j.contains("triggers")) {
        if (!j["triggers"].is_array() || j["triggers"].size() > 16) {
            f.wrong("triggers", "must be a list of at most 16");
        } else {
            for (const json& t : j["triggers"]) {
                LookTrigger trigger;
                if (!t.is_object()) {
                    f.wrong("triggers", "must hold objects with a signal");
                    break;
                }
                Fields tf{t, f.where + ", trigger", {}};
                tf.known({"signal", "threshold"});
                tf.text("signal", trigger.signal);
                tf.number("threshold", trigger.threshold, -1e6, 1e6);
                if (trigger.signal.empty()) {
                    tf.wrong("signal", "must name a signal");
                }
                if (!tf.problem.empty()) {
                    return fail("{}", tf.problem);
                }
                spec.triggers.push_back(std::move(trigger));
            }
        }
    }
    if (j.contains("energy") && !j["energy"].is_null()) {
        if (!j["energy"].is_object()) {
            f.wrong("energy", "must be an object with a signal");
        } else {
            Fields ef{j["energy"], f.where + ", energy", {}};
            ef.known({"signal", "bias"});
            ef.text("signal", spec.energySignal);
            ef.number("bias", spec.energyBias, 0.0, 1.0);
            if (spec.energySignal.empty()) {
                ef.wrong("signal", "must name a signal");
            }
            if (!ef.problem.empty()) {
                return fail("{}", ef.problem);
            }
        }
    }
    if (!f.problem.empty()) {
        return fail("{}", f.problem);
    }
    if (!j.contains("slots") || !j["slots"].is_array() || j["slots"].empty() || j["slots"].size() > kMaxLookSlots) {
        return fail("look picker '{}': 'slots' must be a list of 1 to {}", spec.name, kMaxLookSlots);
    }
    for (const json& s : j["slots"]) {
        auto slot = slotFrom(s, fmt::format("slot {}", spec.slots.size() + 1));
        if (!slot) {
            return fail("look picker '{}': {}", spec.name, slot.error().message);
        }
        if (spec.slotNamed(slot->name) >= 0) {
            return fail("look picker '{}': two slots are named '{}'", spec.name, slot->name);
        }
        spec.slots.push_back(std::move(*slot));
    }
    const auto readLook = [&](const json& look, const std::string& what, Look& into) -> Result<void> {
        std::vector<std::string> unknown;
        into = spec.lookFromJson(look, &unknown);
        if (!look.is_object()) {
            return fail("look picker '{}': {} must be an object of slot to option", spec.name, what);
        }
        if (!unknown.empty()) {
            return fail("look picker '{}': {} names '{}', which is not there", spec.name, what, unknown.front());
        }
        return {};
    };
    if (j.contains("start") && !j["start"].is_null()) {
        if (auto r = readLook(j["start"], "start", spec.start); !r) {
            return std::unexpected(r.error());
        }
    }
    if (j.contains("favourites") && !j["favourites"].is_null()) {
        if (!j["favourites"].is_array() || j["favourites"].size() > kMaxLookFavourites) {
            return fail("look picker '{}': 'favourites' must be a list of at most {}", spec.name, kMaxLookFavourites);
        }
        for (const json& e : j["favourites"]) {
            LookFavourite favourite;
            if (!e.is_object() || !e.contains("look")) {
                return fail("look picker '{}': a favourite must have a name and a look", spec.name);
            }
            Fields ff{e, fmt::format("look picker '{}', favourite {}", spec.name, spec.favourites.size() + 1), {}};
            ff.known({"name", "look"});
            ff.named(favourite.name);
            if (!ff.problem.empty()) {
                return fail("{}", ff.problem);
            }
            if (auto r = readLook(e["look"], fmt::format("favourite '{}'", favourite.name), favourite.look); !r) {
                return std::unexpected(r.error());
            }
            spec.favourites.push_back(std::move(favourite));
        }
    }
    return spec;
}

json lookPickersToJson(const std::vector<LookPickerSpec>& pickers) {
    json out = json::array();
    for (const LookPickerSpec& p : pickers) {
        out.push_back(p.toJson());
    }
    return out;
}

Result<std::vector<LookPickerSpec>> lookPickersFromJson(const json& j) {
    std::vector<LookPickerSpec> out;
    if (j.is_null()) {
        return out;
    }
    if (!j.is_array() || j.size() > kMaxLookPickers) {
        return fail("'lookPickers' must be a list of at most {}", kMaxLookPickers);
    }
    std::set<std::string> names;
    std::map<std::string, std::string> driven; // a layer or a parameter, and the slot that has it
    for (const json& one : j) {
        auto spec = LookPickerSpec::fromJson(one);
        if (!spec) {
            return std::unexpected(spec.error());
        }
        if (!names.insert(spec->name).second) {
            return fail("two look pickers are named '{}'", spec->name);
        }
        for (const LookSlot& slot : spec->slots) {
            const std::string where = spec->name + " / " + slot.name;
            std::set<std::string> what;
            if (slot.kind == LookSlotKind::Layers) {
                for (const LookOption& o : slot.options) {
                    if (!o.layer.empty() && !what.insert("the layer '" + o.layer + "'").second) {
                        return fail("the slot '{}' lists the layer '{}' twice", where, o.layer);
                    }
                }
            } else {
                what.insert("the parameter '" + slot.parameter + "'");
            }
            for (const std::string& thing : what) {
                if (const auto [it, fresh] = driven.emplace(thing, where); !fresh) {
                    return fail("{} is in two slots, '{}' and '{}'", thing, it->second, where);
                }
            }
        }
        out.push_back(std::move(*spec));
    }
    return out;
}

} // namespace avgen::params
