#include "app/look_pickers.hpp"

#include "api/open_for_write.hpp"
#include "core/hash.hpp"
#include "core/log.hpp"
#include "shaders/shader_layers.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <fstream>
#include <functional>

namespace avgen::app {

using params::Look;
using params::LookChange;
using params::LookInputs;
using params::LookMemory;
using params::LookPickerSpec;
using params::LookSlotKind;

namespace {

std::uint64_t mixed(std::uint64_t h, std::uint64_t v) { return h ^ (v + 0x9e3779b97f4a7c15ull + (h << 6u) + (h >> 2u)); }

std::uint64_t keyWithoutFavourites(const LookPickerSpec& spec) {
    nlohmann::json j = spec.toJson();
    j.erase("favourites");
    return std::hash<std::string>{}(j.dump());
}

// A button's press: its value rose through a half since it was last read.
bool pressed(std::optional<float>& last, float now) {
    const bool down = last && *last < 0.5f && now >= 0.5f;
    last = now;
    return down;
}

// A favourite's number, when it is another one than was last read.
std::optional<Look> chosenFavourite(const LookPickerSpec& spec, std::optional<float>& last, float now) {
    const bool changed = last && *last != now;
    last = now;
    const long n = std::lround(now);
    if (!changed || n < 1 || static_cast<std::size_t>(n) > spec.favourites.size()) {
        return std::nullopt;
    }
    return spec.favourites[static_cast<std::size_t>(n - 1)].look;
}

} // namespace

// ---- the list ---------------------------------------------------------------------------------------------------------

std::vector<LookPickerSpec> LookPickers::specs() const {
    std::vector<LookPickerSpec> out;
    out.reserve(pickers_.size());
    for (const Picker& p : pickers_) {
        out.push_back(p.spec);
    }
    return out;
}

LookPickers::Picker* LookPickers::find(std::string_view name) {
    const auto it = std::find_if(pickers_.begin(), pickers_.end(), [&](const Picker& p) { return p.spec.name == name; });
    return it == pickers_.end() ? nullptr : &*it;
}

const LookPickers::Picker* LookPickers::find(std::string_view name) const { return const_cast<LookPickers*>(this)->find(name); }

const LookPickerSpec* LookPickers::spec(std::string_view name) const {
    const Picker* p = find(name);
    return p == nullptr ? nullptr : &p->spec;
}

void LookPickers::set(std::vector<LookPickerSpec> specs, params::ParameterSet& params) {
    if (specs.size() == pickers_.size() &&
        std::equal(specs.begin(), specs.end(), pickers_.begin(), [](const LookPickerSpec& a, const Picker& p) { return keyWithoutFavourites(a) == p.specKey; })) {
        for (std::size_t i = 0; i < specs.size(); ++i) { // only the favourites are others: nothing that plays is touched
            pickers_[i].spec = std::move(specs[i]);
        }
        return;
    }
    unregister(params);
    std::vector<Picker> next;
    next.reserve(specs.size());
    for (LookPickerSpec& spec : specs) {
        Picker p;
        p.specKey = keyWithoutFavourites(spec);
        p.holds = spec.hold;
        p.seconds = spec.transition;
        p.least = spec.minHold;
        for (const params::LookSlot& slot : spec.slots) {
            p.locked.push_back(slot.locked);
        }
        if (Picker* was = find(spec.name); was != nullptr) {
            // The hands stay as they are unless the project now says otherwise.
            p.holds = was->spec.hold == spec.hold ? was->holds : spec.hold;
            p.seconds = was->spec.transition == spec.transition ? was->seconds : spec.transition;
            p.least = was->spec.minHold == spec.minHold ? was->least : spec.minHold;
            for (std::size_t s = 0; s < spec.slots.size(); ++s) {
                const int at = was->spec.slotNamed(spec.slots[s].name);
                if (at >= 0 && was->spec.slots[static_cast<std::size_t>(at)].locked == spec.slots[s].locked) {
                    p.locked[s] = was->locked[static_cast<std::size_t>(at)];
                }
            }
            p.serial = was->serial;
            // Looks are carried over by their names, as a file would be.
            const auto carry = [&](const LookMemory& memory) { return LookMemory::fromJson(spec, memory.toJson(was->spec)); };
            p.kept = carry(was->kept);
            if (was->free.running) {
                p.carried = spec.lookFromJson(was->spec.lookToJson(was->look));
                p.free.takenOver = was->free.takenOver;
                if (!was->free.takenOver) {
                    p.kept = carry(was->free.sequence.memory());
                }
            }
        }
        p.spec = std::move(spec);
        next.push_back(std::move(p));
    }
    pickers_ = std::move(next);
    songStarted_ = false;
    missing_.clear();
    attach(params);
}

void LookPickers::attach(params::ParameterSet& params) {
    using params::ParamDesc;
    const params::ParamFlags flags{.exposed = true, .modulatable = false, .serialized = false};
    for (Picker& p : pickers_) {
        const std::string base = "picker/" + p.spec.name + "/";
        const auto keep = [](auto*& at, auto& param, auto value) {
            at = &param;
            param.setBase(value);
            param.resetFinal();
        };
        keep(p.next, params.add(ParamDesc<float>{.path = base + "next", .hardMin = 0.0f, .hardMax = 1.0f, .label = "next look", .flags = flags}), 0.0f);
        keep(p.hold, params.add(ParamDesc<bool>{.path = base + "hold", .defaultValue = p.spec.hold, .hardMin = false, .hardMax = true, .label = "hold the look", .flags = flags}), p.holds);
        keep(p.favourite, params.add(ParamDesc<int>{.path = base + "favourite", .hardMin = 0, .hardMax = static_cast<int>(params::kMaxLookFavourites), .label = "favourite look", .flags = flags}), 0);
        keep(p.transition, params.add(ParamDesc<float>{.path = base + "transition", .defaultValue = p.spec.transition, .hardMin = 0.0f, .hardMax = 120.0f, .softMin = 0.0f, .softMax = 16.0f, .label = "seconds a look takes to come in", .flags = flags}), p.seconds);
        keep(p.minHold, params.add(ParamDesc<float>{.path = base + "minHold", .defaultValue = p.spec.minHold, .hardMin = 0.0f, .hardMax = 3600.0f, .softMin = 0.0f, .softMax = 60.0f, .label = "least seconds a look stays", .flags = flags}), p.least);
        p.locks.clear();
        for (std::size_t s = 0; s < p.spec.slots.size(); ++s) {
            params::Parameter<bool>* lock = nullptr;
            keep(lock, params.add(ParamDesc<bool>{.path = base + "lock/" + p.spec.slots[s].name, .defaultValue = p.spec.slots[s].locked, .hardMin = false, .hardMax = true, .label = "lock " + p.spec.slots[s].name, .flags = flags}), static_cast<bool>(p.locked[s]));
            p.locks.push_back(lock);
        }
        p.lastNext.reset();
        p.lastFavourite.reset();
    }
}

void LookPickers::readHands(Picker& p) const {
    if (p.next == nullptr) {
        return;
    }
    p.holds = p.hold->base();
    p.seconds = p.transition->base();
    p.least = p.minHold->base();
    for (std::size_t s = 0; s < p.locks.size(); ++s) {
        p.locked[s] = p.locks[s]->base();
    }
}

void LookPickers::keep(Picker& p) {
    if (p.free.running && !p.free.takenOver && !p.free.take && !recorded_) {
        p.kept = p.free.sequence.memory();
    }
}

void LookPickers::detach() {
    for (Picker& p : pickers_) {
        readHands(p);
        p.next = nullptr;
        p.hold = nullptr;
        p.favourite = nullptr;
        p.transition = nullptr;
        p.minHold = nullptr;
        p.locks.clear();
    }
    songStarted_ = false; // the copied tracks point at parameters that are going
}

void LookPickers::unregister(params::ParameterSet& params) {
    for (Picker& p : pickers_) {
        if (p.next == nullptr) {
            continue;
        }
        readHands(p);
        const std::string base = "picker/" + p.spec.name + "/";
        for (const char* leaf : {"next", "hold", "favourite", "transition", "minHold"}) {
            static_cast<void>(params.remove(base + leaf));
        }
        for (const params::LookSlot& slot : p.spec.slots) {
            static_cast<void>(params.remove(base + "lock/" + slot.name));
        }
        p.next = nullptr; // gone: detach() below must not read them again
    }
    detach();
}

// ---- the song's record ------------------------------------------------------------------------------------------------

float LookPickers::songValue(const params::IParameter* param, float base, const params::TimelineClock& clock) const {
    float value = base;
    for (const params::Track& track : songTracks_) {
        if (track.param == param) {
            value = params::applyTrackMode(track.mode, value, track.evaluate(clock.at(track.timeBase))[0]);
        }
    }
    return value;
}

void LookPickers::restartSong(const LookFrame& frame) {
    songStarted_ = true;
    songSteps_ = 0;
    bool withSources = false;
    for (Picker& p : pickers_) {
        const LookPickerSpec& spec = p.spec;
        p.song = Song{};
        for (const params::LookTrigger& t : spec.triggers) {
            p.song.heard.push_back(frame.signals->rebuilds(t.signal));
            withSources = withSources || p.song.heard.back();
        }
        withSources = withSources || !spec.energySignal.empty();
        p.song.sequence.begin(spec, {}, spec.start, 0.0);
        const Look& first = p.song.sequence.current();
        p.song.shown.push_back(Shown{LookChange{0.0, 0.0f, first}, params::mixOf(spec, first), p.song.sequence.memory().picks});
    }
    frame.signals->restart(withSources);
}

void LookPickers::extend(const LookFrame& frame) {
    // What the record is a function of.
    std::uint64_t key = mixed(0x10c5a11ull, frame.songKey);
    for (const Picker& p : pickers_) {
        key = mixed(key, p.specKey);
    }
    const auto mine = [&](const params::Track& track) {
        return track.enabled && track.param != nullptr && !track.keys.empty() && track.target.starts_with("picker/");
    };
    const bool tracks = frame.timeline != nullptr && frame.timeline->enabled;
    if (tracks) {
        for (const params::Track& track : frame.timeline->tracks()) {
            if (!mine(track)) {
                continue;
            }
            key = mixed(key, std::hash<std::string>{}(track.target));
            if (track.target.ends_with("/favourite")) { // then what the favourites are matters to the song
                for (const Picker& p : pickers_) {
                    for (const params::LookFavourite& f : p.spec.favourites) {
                        key = mixed(key, std::hash<std::string>{}(p.spec.lookToJson(f.look).dump()));
                    }
                }
            }
            key = mixed(key, static_cast<std::uint64_t>(track.timeBase) | static_cast<std::uint64_t>(track.mode) << 8u);
            key = mixed(key, std::bit_cast<std::uint64_t>(track.loopLength));
            for (const params::Key& k : track.keys) {
                key = mixed(key, std::bit_cast<std::uint64_t>(k.time));
                key = mixed(key, std::bit_cast<std::uint32_t>(k.value[0]) | static_cast<std::uint64_t>(k.interp) << 32u);
                key = mixed(key, std::bit_cast<std::uint32_t>(k.tangentIn[0]) |
                                     static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(k.tangentOut[0])) << 32u);
            }
        }
    }
    if (!songStarted_ || key != songKey_) {
        songKey_ = key;
        songTracks_.clear();
        if (tracks) {
            std::copy_if(frame.timeline->tracks().begin(), frame.timeline->tracks().end(), std::back_inserter(songTracks_), mine);
        }
        restartSong(frame);
    }
    const auto last = static_cast<std::uint64_t>(std::floor(std::max(frame.seconds, 0.0) * kLookRate + 1e-6));
    for (; songSteps_ <= last; ++songSteps_) {
        const std::uint64_t k = songSteps_;
        const double now = static_cast<double>(k) / kLookRate;
        const signals::SignalBus& bus = frame.signals->step(k);
        const params::TimelineClock clock{now, frame.signals->beats()};
        for (Picker& p : pickers_) {
            const LookPickerSpec& spec = p.spec;
            LookInputs in;
            in.time = now;
            in.dt = k == 0 ? 0.0 : 1.0 / kLookRate;
            in.hold = songValue(p.hold, spec.hold ? 1.0f : 0.0f, clock) >= 0.5f;
            in.transition = songValue(p.transition, spec.transition, clock);
            in.minHold = songValue(p.minHold, spec.minHold, clock);
            for (std::size_t s = 0; s < spec.slots.size(); ++s) {
                in.locked.push_back(songValue(p.locks[s], spec.slots[s].locked ? 1.0f : 0.0f, clock) >= 0.5f);
            }
            in.next = pressed(p.song.lastNext, songValue(p.next, 0.0f, clock));
            in.go = chosenFavourite(spec, p.song.lastFavourite, songValue(p.favourite, 0.0f, clock));
            p.song.ears.listen(spec, bus, in, p.song.heard);
            if (k == 0) {
                in.triggered = false; // the song's first beat is no change: the first look has only just come
            }
            if (!spec.energySignal.empty() && !frame.signals->rebuilds(spec.energySignal)) {
                in.energy.reset();
            }
            if (auto change = p.song.sequence.step(spec, in)) {
                const Shown& before = p.song.shown.back();
                Shown shown;
                shown.from = params::blendMix(spec, before.from, before.change.look,
                                              params::easeLook(now - before.change.at, before.change.transition));
                shown.change = std::move(*change);
                shown.picks = p.song.sequence.memory().picks;
                p.song.shown.push_back(std::move(shown));
            }
        }
    }
}

const LookPickers::Shown& LookPickers::shownAt(const Song& song, double seconds) {
    // `at` lies on the record's grid and a frame's second beside it: within a microsecond they are the same instant.
    const auto after = std::upper_bound(song.shown.begin() + 1, song.shown.end(), seconds + 1e-6,
                                        [](double t, const Shown& s) { return t < s.change.at; });
    return *(after - 1);
}

// ---- the frame --------------------------------------------------------------------------------------------------------

void LookPickers::present(Picker& p, const Shown& shown, double now, bool song) {
    p.progress = params::easeLook(now - shown.change.at, shown.change.transition);
    p.mix = params::blendMix(p.spec, shown.from, shown.change.look, p.progress);
    p.look = shown.change.look;
    p.transitionNow = shown.change.transition;
    p.since = now - shown.change.at;
    if (p.progress < 1.0f) {
        p.from = shown.from;
    } else {
        p.from.clear();
    }
    if (p.serial == 0 || p.shownAt != shown.change.at || p.showsSong != song) {
        ++p.serial;
    }
    p.shownAt = shown.change.at;
    p.showsSong = song;
}

void LookPickers::takeOver(Picker& p, double seconds) {
    const Shown& shown = shownAt(p.song, seconds);
    LookMemory memory;
    for (const Shown& s : p.song.shown) {
        memory.add(s.change.look);
        if (&s == &shown) {
            break;
        }
    }
    memory.picks = shown.picks;
    p.free = Free{};
    p.free.running = true;
    p.free.takenOver = true;
    p.free.sequence.begin(p.spec, std::move(memory), shown.change.look, 0.0);
    p.free.shown = shown;
    p.free.shown.change.at = shown.change.at - seconds;
    p.free.sequence.setLastChange(p.free.shown.change.at);
}

void LookPickers::stepFree(Picker& p, const LookFrame& frame, bool asks, const std::optional<Look>& go, bool liveTrigger) {
    Free& f = p.free;
    f.clock += std::max(frame.dt, 0.0);
    LookInputs in;
    in.time = f.clock;
    in.dt = std::max(frame.dt, 0.0);
    f.ears.listen(p.spec, *frame.bus, in);
    in.triggered = in.triggered || liveTrigger;
    in.hold = p.hold->value();
    in.transition = p.transition->value();
    in.minHold = p.minHold->value();
    for (const auto* lock : p.locks) {
        in.locked.push_back(lock->value());
    }
    in.next = asks;
    in.go = go;
    if (auto change = f.sequence.step(p.spec, in)) {
        Shown shown;
        shown.from = params::blendMix(p.spec, f.shown.from, f.shown.change.look,
                                      params::easeLook(f.clock - f.shown.change.at, f.shown.change.transition));
        shown.change = std::move(*change);
        f.shown = std::move(shown);
        if (!f.takenOver && !f.take) {
            ++keptSerial_;
        }
    }
}

void LookPickers::update(const LookFrame& frame) {
    if (pickers_.empty() || pickers_.front().next == nullptr) {
        return;
    }
    if (recorded_) {
        for (Picker& p : pickers_) {
            if (!p.free.running) { // a take of a project whose pickers it says nothing of: the look they begin with
                p.free = Free{};
                p.free.running = true;
                p.free.sequence.begin(p.spec, {}, p.spec.start, 0.0);
                const Look& first = p.free.sequence.current();
                p.free.shown = Shown{LookChange{0.0, 0.0f, first}, params::mixOf(p.spec, first), 0};
            }
            p.free.clock += frame.step ? std::max(frame.dt, 0.0) : 0.0;
            present(p, p.free.shown, p.free.clock, false);
        }
        return;
    }
    if (frame.song) {
        extend(frame);
    }
    for (Picker& p : pickers_) {
        // A person's hands: the values without the timeline's.
        const bool nextPressed = pressed(p.lastNext, p.next->base());
        std::optional<Look> go = chosenFavourite(p.spec, p.lastFavourite, static_cast<float>(p.favourite->base()));
        if (frame.step) {
            if (p.wants) {
                go = std::exchange(p.wants, std::nullopt);
            }
        }
        const bool asks = frame.step ? std::exchange(p.wantsNext, false) || nextPressed : nextPressed;
        if (!frame.step && (asks || go)) { // only looked at: kept for the frame that steps
            p.wantsNext = p.wantsNext || asks;
            p.wants = go ? go : p.wants;
        }

        if (frame.song && !p.free.takenOver) {
            if (p.free.running) { // the input was stopped
                keep(p);
                p.free = Free{};
            }
            bool theirs = p.hold->base() != p.spec.hold;
            for (std::size_t s = 0; s < p.locks.size(); ++s) {
                theirs = theirs || p.locks[s]->base() != p.spec.slots[s].locked;
            }
            bool liveTrigger = false;
            if (frame.step) {
                std::vector<bool> only(p.song.heard);
                only.flip();
                LookInputs heard;
                p.free.ears.listen(p.spec, *frame.bus, heard, only);
                liveTrigger = heard.triggered && !p.hold->value();
            }
            if (!frame.step || !(theirs || asks || go || liveTrigger)) {
                present(p, shownAt(p.song, frame.seconds), frame.seconds, true);
                continue;
            }
            takeOver(p, frame.seconds);
            stepFree(p, frame, asks, go, liveTrigger);
            present(p, p.free.shown, p.free.clock, false);
            continue;
        }
        if (p.free.running && p.free.take != frame.take) {
            keep(p);
            p.free = Free{};
        }
        if (!p.free.running) {
            // Out of a song, or for the first time: from what shows, with what earlier shows left.
            const bool over = std::exchange(p.free.takenOver, false);
            Look start = frame.take ? p.spec.start : p.carried ? *p.carried : p.look.empty() ? p.spec.start : p.look;
            p.carried.reset();
            p.free = Free{};
            p.free.running = true;
            p.free.takenOver = over && frame.song;
            p.free.take = frame.take;
            p.free.sequence.begin(p.spec, p.spec.keepMemory && !frame.take ? p.kept : LookMemory{}, start, 0.0);
            const Look& first = p.free.sequence.current();
            p.free.shown = Shown{LookChange{0.0, 0.0f, first}, params::mixOf(p.spec, first), 0};
        } else if (p.free.takenOver && !frame.song) {
            p.free.takenOver = false; // the input was started: this is the show now
        }
        if (frame.step && (frame.dt > 0.0 || asks || go)) {
            stepFree(p, frame, asks, go, false);
        }
        present(p, p.free.shown, p.free.clock, false);
    }
}

void LookPickers::seeked() {
    for (Picker& p : pickers_) {
        p.wantsNext = false;
        p.wants.reset();
        if (!p.free.takenOver || p.next == nullptr) {
            continue;
        }
        bool theirs = p.hold->base() != p.spec.hold;
        for (std::size_t s = 0; s < p.locks.size(); ++s) {
            theirs = theirs || p.locks[s]->base() != p.spec.slots[s].locked;
        }
        if (!theirs) {
            p.free = Free{};
        }
    }
}

void LookPickers::showSongAt(const LookFrame& frame) {
    if (pickers_.empty() || pickers_.front().next == nullptr || recorded_) {
        return;
    }
    extend(frame);
    for (Picker& p : pickers_) {
        if (!p.free.takenOver) {
            present(p, shownAt(p.song, frame.seconds), frame.seconds, true);
        }
    }
}

void LookPickers::apply(params::ParameterSet& params, const shaders::ShaderLayerSet& layers, std::string_view prefix) const {
    const auto missing = [&](const std::string& what) {
        if (missing_.insert(what).second) {
            log::warn("look picker: {}", what);
        }
    };
    for (const Picker& p : pickers_) {
        for (std::size_t s = 0; s < p.mix.size() && s < p.spec.slots.size(); ++s) {
            const params::LookSlot& slot = p.spec.slots[s];
            if (!slot.parameter.starts_with(prefix)) {
                continue;
            }
            if (slot.kind == LookSlotKind::Layers) {
                std::vector<int> order(slot.options.size(), 0);
                std::vector<bool> background(slot.options.size(), false);
                std::vector<params::IParameter*> opacity(slot.options.size(), nullptr);
                for (std::size_t o = 0; o < slot.options.size(); ++o) {
                    if (slot.options[o].layer.empty()) {
                        continue;
                    }
                    const auto& all = layers.layers();
                    const auto it = std::find_if(all.begin(), all.end(), [&](const auto& l) { return l->name == slot.options[o].layer; });
                    if (it == all.end()) {
                        missing("no shader layer '" + slot.options[o].layer + "'");
                        continue;
                    }
                    order[o] = static_cast<int>(it - all.begin());
                    background[o] = (*it)->stage == shaders::LayerStage::Background;
                    opacity[o] = (*it)->opacityParam;
                }
                const std::vector<float> shown = params::layerOpacities(p.mix[s], order, background);
                for (std::size_t o = 0; o < shown.size(); ++o) {
                    if (opacity[o] != nullptr) { // on top of the layer's own opacity
                        opacity[o]->setFinalComponent(0, opacity[o]->finalComponent(0) * shown[o]);
                    }
                }
                continue;
            }
            if (p.mix[s].empty()) {
                continue;
            }
            params::IParameter* param = params.find(slot.parameter);
            if (param == nullptr) {
                missing("no parameter '" + slot.parameter + "'");
                continue;
            }
            for (std::size_t c = 0; c < param->componentCount(); ++c) {
                param->setFinalComponent(c, p.mix[s][std::min(c, p.mix[s].size() - 1)]);
            }
        }
    }
}

bool LookPickers::writes(std::string_view prefix) const {
    return std::any_of(pickers_.begin(), pickers_.end(), [&](const Picker& p) {
        return std::any_of(p.spec.slots.begin(), p.spec.slots.end(),
                           [&](const params::LookSlot& slot) { return slot.parameter.starts_with(prefix); });
    });
}

bool LookPickers::listensTo(std::string_view signal) const {
    return std::any_of(pickers_.begin(), pickers_.end(), [&](const Picker& p) {
        return p.spec.energySignal == signal ||
               std::any_of(p.spec.triggers.begin(), p.spec.triggers.end(), [&](const params::LookTrigger& t) { return t.signal == signal; });
    });
}

// ---- wishes -----------------------------------------------------------------------------------------------------------

bool LookPickers::next(std::string_view name) {
    Picker* p = find(name);
    if (p == nullptr) {
        return false;
    }
    p->wantsNext = true;
    return true;
}

bool LookPickers::go(std::string_view name, const Look& look) {
    Picker* p = find(name);
    if (p == nullptr) {
        return false;
    }
    p->wants = look;
    p->wantsNext = false;
    return true;
}

bool LookPickers::setHold(std::string_view name, bool on) {
    Picker* p = find(name);
    if (p == nullptr) {
        return false;
    }
    p->holds = on;
    if (p->hold != nullptr) {
        p->hold->setBase(on);
    }
    return true;
}

bool LookPickers::setLocked(std::string_view name, std::string_view slot, bool on) {
    Picker* p = find(name);
    const int at = p == nullptr ? -1 : p->spec.slotNamed(slot);
    if (at < 0) {
        return false;
    }
    p->locked[static_cast<std::size_t>(at)] = on;
    if (!p->locks.empty()) {
        p->locks[static_cast<std::size_t>(at)]->setBase(on);
    }
    return true;
}

bool LookPickers::forget(std::string_view name) {
    Picker* p = find(name);
    if (p == nullptr) {
        return false;
    }
    p->kept.looks.clear();
    if (p->free.running) {
        p->free.sequence.forget();
    }
    ++keptSerial_;
    return true;
}

bool LookPickers::saveFavourite(std::string_view name) {
    Picker* p = find(name);
    if (p == nullptr || p->look.empty() || p->spec.favourites.size() >= params::kMaxLookFavourites) {
        return false;
    }
    p->spec.favourites.push_back({p->spec.freeFavouriteName(), p->look});
    return true;
}

// ---- takes ------------------------------------------------------------------------------------------------------------

void LookPickers::setRecorded(bool on) {
    if (on == recorded_) {
        return;
    }
    for (Picker& p : pickers_) {
        keep(p);
        p.free = Free{};
        p.carried.reset();
    }
    recorded_ = on;
}

void LookPickers::showRecorded(std::string_view name, const Look& look, float transition) {
    Picker* p = find(name);
    if (p == nullptr) {
        return;
    }
    Free& f = p->free;
    const bool first = !f.running;
    if (first) {
        f = Free{};
        f.running = true;
        f.sequence.begin(p->spec, {}, look, 0.0);
    }
    Shown shown;
    shown.from = first ? params::mixOf(p->spec, look)
                               : params::blendMix(p->spec, f.shown.from, f.shown.change.look,
                                                  params::easeLook(f.clock - f.shown.change.at, f.shown.change.transition));
    f.sequence.show(p->spec, look, f.clock);
    shown.change = LookChange{f.clock, first ? 0.0f : transition, f.sequence.current()};
    f.shown = std::move(shown);
}

nlohmann::json LookPickers::fadesUnderWay() const {
    nlohmann::json out = nlohmann::json::object();
    for (const Picker& p : pickers_) {
        if (p.from.size() != p.spec.slots.size() || p.from.empty()) {
            continue;
        }
        nlohmann::json from = nlohmann::json::object();
        for (std::size_t s = 0; s < p.from.size(); ++s) {
            from[p.spec.slots[s].name] = p.from[s];
        }
        out[p.spec.name] = {{"since", p.since}, {"transition", p.transitionNow}, {"from", std::move(from)}};
    }
    return out;
}

bool LookPickers::resumeRecorded(std::string_view name, const nlohmann::json& fade) {
    Picker* p = find(name);
    if (p == nullptr || !p->free.running || !fade.is_object()) {
        return false;
    }
    const auto number = [&](const char* key) { const auto it = fade.find(key); return it != fade.end() && it->is_number() ? it->get<double>() : -1.0; };
    const double since = number("since");
    const double transition = number("transition");
    const auto given = fade.find("from");
    if (since < 0.0 || !(transition > since) || given == fade.end() || !given->is_object()) {
        return false;
    }
    Shown& shown = p->free.shown;
    params::LookMix from = params::mixOf(p->spec, shown.change.look);
    for (std::size_t s = 0; s < from.size(); ++s) {
        const auto slot = given->find(p->spec.slots[s].name);
        if (slot == given->end() || !slot->is_array() || slot->size() != from[s].size()) {
            return false;
        }
        for (std::size_t c = 0; c < from[s].size(); ++c) {
            if (!(*slot)[c].is_number()) {
                return false;
            }
            from[s][c] = (*slot)[c].get<float>();
        }
    }
    shown.from = std::move(from);
    shown.change.at = p->free.clock - since;
    shown.change.transition = static_cast<float>(transition);
    return true;
}

// ---- what is shown and kept -------------------------------------------------------------------------------------------

std::vector<LookPickerStatus> LookPickers::status() const {
    std::vector<LookPickerStatus> out;
    for (const Picker& p : pickers_) {
        LookPickerStatus s;
        s.name = p.spec.name;
        s.look = p.look;
        s.transition = p.transitionNow;
        s.progress = p.progress;
        s.serial = p.serial;
        s.hold = p.hold != nullptr ? p.hold->base() : p.holds;
        for (std::size_t i = 0; i < p.locked.size(); ++i) {
            s.locked.push_back(i < p.locks.size() ? p.locks[i]->base() : static_cast<bool>(p.locked[i]));
        }
        s.song = !p.free.running;
        s.waiting = p.free.running && p.free.sequence.waiting();
        s.remembered = p.free.running ? p.free.sequence.memory().looks.size() : p.kept.looks.size();
        s.refused = p.free.running ? p.free.sequence.refused() : p.song.sequence.refused();
        out.push_back(std::move(s));
    }
    return out;
}

nlohmann::json LookPickers::keptMemory() const {
    nlohmann::json out = nlohmann::json::object();
    for (const Picker& p : pickers_) {
        if (!p.spec.keepMemory) {
            continue;
        }
        const bool live = p.free.running && !p.free.takenOver && !p.free.take && !recorded_;
        const LookMemory& memory = live ? p.free.sequence.memory() : p.kept;
        if (memory.picks > 0 || !memory.looks.empty()) {
            out[p.spec.name] = memory.toJson(p.spec);
        }
    }
    return out;
}

void LookPickers::setKeptMemory(const nlohmann::json& kept) {
    for (Picker& p : pickers_) {
        const auto it = kept.is_object() ? kept.find(p.spec.name) : kept.end();
        p.kept = it != kept.end() ? LookMemory::fromJson(p.spec, *it) : LookMemory{};
    }
}

std::vector<std::string> LookPickers::liveOnly(std::string_view name) const {
    std::vector<std::string> out;
    if (const Picker* p = find(name); p != nullptr) {
        for (std::size_t i = 0; i < p->song.heard.size() && i < p->spec.triggers.size(); ++i) {
            if (!p->song.heard[i]) {
                out.push_back(p->spec.triggers[i].signal);
            }
        }
    }
    return out;
}

// ---- the store --------------------------------------------------------------------------------------------------------

std::filesystem::path LookMemoryStore::fileFor(const std::filesystem::path& project) const {
    std::error_code ec;
    const std::filesystem::path whole = std::filesystem::weakly_canonical(project, ec);
    const std::string name = (ec ? project.lexically_normal() : whole).string();
    std::vector<std::uint8_t> bytes(name.begin(), name.end());
    return folder_ / (fastHash128(bytes).hex() + ".json");
}

nlohmann::json LookMemoryStore::get(const std::filesystem::path& project) {
    const std::filesystem::path file = fileFor(project);
    if (const auto it = memories_.find(file); it != memories_.end()) {
        return it->second;
    }
    std::ifstream in(file, std::ios::binary);
    const nlohmann::json doc = in ? nlohmann::json::parse(in, nullptr, false) : nlohmann::json();
    nlohmann::json memory = doc.is_object() ? doc.value("pickers", nlohmann::json::object()) : nlohmann::json::object();
    memories_[file] = memory;
    return memory;
}

void LookMemoryStore::put(const std::filesystem::path& project, nlohmann::json memory) {
    const std::filesystem::path file = fileFor(project);
    if (get(project) == memory) {
        return;
    }
    memories_[file] = std::move(memory);
    unwritten_[file] = project;
}

Result<void> LookMemoryStore::write() {
    for (auto it = unwritten_.begin(); it != unwritten_.end(); it = unwritten_.erase(it)) {
        std::error_code ec;
        std::filesystem::create_directories(folder_, ec);
        const nlohmann::json doc{{"project", it->second.string()}, {"pickers", memories_[it->first]}};
        if (auto r = api::writeFileAtomic(it->first, doc.dump() + "\n"); !r) {
            return r;
        }
    }
    return {};
}

} // namespace avgen::app
