#include "app/engine.hpp"
#include "app/take_recorder.hpp"
#include "api/asset_root.hpp"
#include "api/copy_place.hpp"
#include "api/open_for_write.hpp"
#include "app/seen_copy.hpp"
#include "app/take_run.hpp"
#include "take/replay_input.hpp"
#include "core/grid_instant.hpp"
#include "audio/capture_coreaudio.hpp"
#include "app/contact_scan.hpp"
#include "app/project_paths.hpp"

#include "scene/authored_cut.hpp"

#include "organism/mushroom.hpp"
#include "scene/tree_generated.hpp"

#include "seq/layer_sink.hpp"
#include "seq/section_actions.hpp"
#include "stage/setpiece.hpp"

#include "core/phase_profiler.hpp"
#include "core/interaction_latency.hpp"
#include "core/phase2_probe.hpp" // TEMPORARY: ui-responsiveness phase 2
#include <unistd.h>
#include <stdexcept>
#include <atomic>
#include <bit>
#include <optional>

#include <cstdlib>
#include <string_view>
#include <functional>
#include <map>
#include <set>

#include "assets/image.hpp"
#include "core/hash.hpp"
#include "analysis/analysis_cache.hpp"
#include "sonic/timbre.hpp"
#include "core/json_file.hpp"
#include "core/log.hpp"
#include "core/vortex.hpp"
#include "core/wind.hpp"
#include "params/limited.hpp"
#include "params/serialization.hpp"
#include "world/effects/distortion_frame.hpp"
#include "world/effects/effect_params.hpp"
#include "world/effects/effect_registry.hpp"
#include "world/effects/particle_emitter.hpp"
#include "world/effects/entity_fx.hpp"
#include "world/effects/history_bank.hpp"
#include "world/effects/ribbon_frame.hpp"
#include "world/effects/shell_frame.hpp"
#include "world/effects/star_field.hpp"
#include "world/effects/transform_frame.hpp"

#include <fmt/ranges.h>

#include <nlohmann/json.hpp>

#include <fstream>

#include <algorithm>
#include <cmath>
#include <cctype>
#include <cstring>
#include <chrono>
#include <thread>

namespace avgen::app {

namespace {

// ADR-870: the deterministic signals, declared first on every bus that carries them and always in
// this order, so the engine's bus and a seek replay's bus give each the same id -- which is what
// lets the replay's `MusicRuntime` (it holds its ids) and its values be handed back to the engine.
void declareFrameSignals(signals::SignalBus& bus, signals::AudioSignals& audio, Engine::TimeSignals& time,
                         MusicRuntime& music, sonic::SonicRuntime& sonic) {
    audio = signals::AudioSignals::declare(bus);
    time.seconds = bus.declare("time.seconds", 0.0f, 3600.0f);
    time.progress = bus.declare("time.progress");
    time.playing = bus.declare("time.playing");
    time.beatPhase = bus.declare("beat.phase");
    time.beatPulse = bus.declare("beat.pulse", 0.0f, 1.0f, true);
    // ADR-896: counted from beat 1 of bar 1, so a pickup before it is negative.
    time.beatCount = bus.declare("beat.count", -100000.0f, 100000.0f);
    time.bpm = bus.declare("beat.bpm", 0.0f, 300.0f);
    time.barPhase = bus.declare("beat.bar");
    time.phrasePhase = bus.declare("beat.phrase");
    time.phraseCount = bus.declare("beat.phraseCount", -100000.0f, 100000.0f);
    time.phrasePulse = bus.declare("beat.phrasePulse", 0.0f, 1.0f, true);
    time.sectionPhase = bus.declare("beat.section");
    time.sectionCount = bus.declare("beat.sectionCount", -100000.0f, 100000.0f);
    music.declare(bus); // music.beat ... music.impact (ADR-073)
    // ADR-899: the sequence's authored section timeline, on the bus a seek replays.
    time.timelineSection = bus.declare("section.index", -1.0f, 1024.0f);
    time.timelineProgress = bus.declare("section.progress");
    time.timelineEnergy = bus.declare("section.energy");
    time.timelineChange = bus.declare("section.change", 0.0f, 1.0f, true);
    // What the route-source picker shows beside the names whose meaning changed (ADR-896) or is new
    // (ADR-899).
    bus.setLabel(time.beatCount, "beat number (0 = bar 1, beat 1)");
    bus.setLabel(time.barPhase, "position in the bar (0 = the downbeat)");
    bus.setLabel(time.phrasePhase, "position in the phrase");
    bus.setLabel(time.sectionPhase, "position in the counted section (bars x phrases)");
    bus.setLabel(time.timelineSection, "section number (Sequence section timeline, -1 = none)");
    bus.setLabel(time.timelineProgress, "progress through the current section");
    bus.setLabel(time.timelineEnergy, "energy of the current section");
    bus.setLabel(time.timelineChange, "section change (a new section begins)");
    // ADR-1020: sonic.*, timbre.*, notes.* -- last, so every id above is the one it always was.
    sonic.declare(bus);
    // ADR-1724: after everything older, for the same reason.
    time.clockSource = bus.declare("beat.source", 0.0f, 4.0f);
    bus.setLabel(time.clockSource, "which clock the beat is (0 none, 1 MIDI clock, 2 analysed file grid: no lock state, "
                                   "3 live with no MIDI clock: the transport tempo, 4 manual: the tempo override and a marked beat)");
}

} // namespace

// ---- ADR-870: the signal bus a seek replays -------------------------------------------------
//
// A play builds its bus once per frame in `Engine::update`: the offline analysis frames up to the
// frame's instant, the beat clock, the music classifier. Offline, with an analysed track, all of it
// is a pure function of the frame sequence, so a replay stepping the same instants on its own copy
// of the pipeline sees the bus the play saw. This is that copy: its own `SignalClock` and its own
// bus, driven by the engine's own `consumeAnalysis` and `advanceClock`.
//
// Not replayed, and not on this bus: control sources and OSC/MIDI (`sources_`, `controlHub_`), the
// scene states (`state.*`) and the entity-derived signals -- the first two are not functions of
// time, the last is the entity world's own output. The replay's bodies read them as absent, as
// every replay before this read everything.
//
// ADR-901: and the project's own routes ride along. A route's chain is history -- its smoothing,
// its envelope, and since ADR-900 its delay line -- and a seek used to reset it, so every route with
// an attack, a decay or a delay landed somewhere a play never was. Each replayed step now also
// builds the signals those routes read (this bus, plus every pure-in-time source sampled at the
// step's instant, on a scratch bus laid out like the engine's) and advances their chains without
// writing their targets; the chain states ride in the checkpoints. A route whose source is not a
// function of time (control, state, entity, envelope and random sources) is not replayed and is
// reset by the seek as before. Reactions (ADR-870) are advanced by the composition, which also
// applies them, and are left alone here.
class Engine::ReplaySignals final : public entity::ReplaySignalSource {
public:
    explicit ReplaySignals(Engine& engine) : engine_(engine) {
        signals::AudioSignals audio;
        Engine::TimeSignals time;
        declareFrameSignals(zeroBus_, audio, time, zero_.music, zero_.sonic);
        bus_ = zeroBus_;
    }

    // What this seek's frames read that the pipeline does not carry, fixed for the seek -- and none
    // of where the last seek landed. ADR-901: the seek has just reset the routes' chains in the
    // modulator, so a landing is only good for the seek that made it. `exactAt` must mean that this
    // seek's replay stands at the target; the first version kept the last landing, and a second seek
    // to the same instant with no composition to drive the replay skipped it and left every
    // replayed route reset (a render job seeks twice to its first frame: its warm-up, then for real).
    void begin(bool playing, double duration) {
        playing_ = playing;
        duration_ = duration;
        lastBuilt_ = -1.0;
        prepareRoutes();
    }

    [[nodiscard]] const signals::SignalBus& bus() const override { return bus_; }

    void reset() override {
        state_ = zero_;
        bus_ = zeroBus_;
        started_ = false;
        exact_ = true;
        lastBuilt_ = -1.0;
        if (replaysRoutes_) {
            engine_.modulator_.resetChainStates(pick());
        }
    }

    void build(double now, double dt) override {
        if (!started_) {
            // A replay that did not begin at zero (the window, `SeekMode::Window`) consumed the
            // whole track in its first frame: not the pipeline a play had.
            started_ = true;
            exact_ = now == 0.0;
        }
        bus_.clearEvents(); // the end of the previous frame, where `Engine::update` clears them
        const FrameTime time{now, dt, 0};
        const bool fresh = engine_.consumeAnalysis(state_, bus_, now);
        ClockInputs in;
        in.bpm = engine_.resolvedTempo(state_, false).second;
        in.position = now; // the offline transport sits at the frame's instant
        in.duration = duration_;
        in.playing = playing_;
        if (engine_.liveTempo()) { // ADR-3359: a replay hears no clock
            in.live = true;
            in.liveBeat.dt = dt;
            in.liveBeat.transportBpm = in.bpm;
        }
        const bool pulse = engine_.advanceClock(state_, bus_, time, fresh, in);
        engine_.publishContactFeeds(bus_, now, dt); // ADR-3256
        lastPulse_ = pulse;
        lastBpm_ = in.bpm;
        lastBuilt_ = now;
        if (replaysRoutes_ || samplesSources_) {
            sampleSources(time, in.bpm, pulse);
        }
        if (replaysRoutes_) {
            engine_.modulator_.advanceChains(sampling_, time.deltaTime, pick());
        }
    }

    struct Checkpoint final : entity::HostCheckpoint {
        SignalClock clock;
        std::vector<float> values; // the bus: continuous values persist between analysis frames
        std::vector<params::ProcessorChain::State> routes; // ADR-901: the replayed routes' chains
        std::size_t measured = 0;
        [[nodiscard]] std::size_t bytes() const override { return measured; }
    };

    [[nodiscard]] std::shared_ptr<const entity::HostCheckpoint> capture() const override {
        auto c = std::make_shared<Checkpoint>();
        c->clock = state_;
        c->values.resize(bus_.size());
        for (std::size_t i = 0; i < bus_.size(); ++i) {
            c->values[i] = bus_.value(static_cast<signals::SignalId>(i));
        }
        std::size_t routeBytes = 0;
        if (replaysRoutes_) {
            c->routes = engine_.modulator_.chainStates(pick());
            for (const auto& s : c->routes) {
                routeBytes += sizeof(s) + s.history.capacity() * sizeof(params::ProcessorChain::DelaySample);
            }
        }
        c->measured = sizeof(Checkpoint) + c->values.size() * sizeof(float) + routeBytes +
                      (c->clock.latest.magnitude.size() + c->clock.latest.spectrum.size()) * sizeof(float);
        return c;
    }

    void restore(const entity::HostCheckpoint& checkpoint) override {
        const auto& c = static_cast<const Checkpoint&>(checkpoint);
        state_ = c.clock;
        for (std::size_t i = 0; i < c.values.size() && i < bus_.size(); ++i) {
            bus_.set(static_cast<signals::SignalId>(i), c.values[i]);
        }
        if (replaysRoutes_) {
            engine_.modulator_.restoreChainStates(pick(), c.routes);
        }
        started_ = true;
        exact_ = true; // only an exact replay records checkpoints
    }

    // ADR-901: the replayed routes and the sources they sample are inputs too, so an edited route or
    // score drops the checkpoints its chain states were recorded under.
    [[nodiscard]] std::uint64_t inputKey() const override {
        const std::uint64_t key = engine_.replaySignalKey(playing_);
        return replaysRoutes_ ? key ^ (routesKey_ + 0x9e3779b97f4a7c15ull + (key << 6) + (key >> 2)) : key;
    }

    // Whether the pipeline now stands where a play from zero stands after its frame at `target`.
    [[nodiscard]] bool exactAt(double target) const {
        return started_ && exact_ && std::abs(lastBuilt_ - target) <= 1e-9;
    }

    // Without an entity replay to ride on (no composition, or a replay that was not exact): the
    // pipeline alone, on the grid `EntityWorld::seekExact` steps -- the seek's grid (ADR-2239: the
    // engine's `seekStep_`, 1/60 unless a render job set its fps), instants spelled k / rate for an
    // integral rate and k * dt otherwise, dt = 0 at zero, and one short step to a target between two instants.
    void runTo(double target) {
        reset();
        const double dt = std::max(engine_.seekStep_, 1e-3);
        // k / rate, the film's own spelling (core/time `frameInstant`, ADR-2383); `k * dt` is one ulp off it for 42% of
        // the frames at 30000/1001, so an NTSC range would land beside a render from 0.
        const double rate = engine_.seekRate_;
        const auto instant = [&](std::uint64_t k) { return gridInstant(k, rate); };
        const double exactSteps = std::max(target, 0.0) / dt;
        auto last = static_cast<std::uint64_t>(std::llround(exactSteps));
        const bool onGrid = std::abs(exactSteps - static_cast<double>(last)) <= 1e-6;
        if (!onGrid) {
            last = static_cast<std::uint64_t>(std::floor(exactSteps));
        }
        const std::uint64_t first = engine_.firstReplayed(last, 1.0 / dt);
        core::replayBegins(engine_.replayControl_, last + 1 - first);
        for (std::uint64_t k = first; k <= last && core::replayProceeds(engine_.replayControl_); ++k) {
            build(instant(k), k == 0 ? 0.0 : instant(k) - instant(k - 1));
        }
        if (!onGrid) {
            build(target, target - instant(last));
        }
        lastBuilt_ = target;
    }

    [[nodiscard]] const SignalClock& state() const { return state_; }
    // ADR-1168: the control replay applies every route itself; its signal replay must not also advance the
    // pure-in-time ones (they would integrate twice).
    void withoutRoutes() { replaysRoutes_ = false; }
    // ADR-3392: the sources and stems sampled at every step (`sampling`), with no route advanced.
    void sourcesAlone() {
        replaysRoutes_ = false;
        samplesSources_ = true;
        sampling_ = engine_.bus_;
    }
    // ADR-1168: the last built step's beat pulse and tempo, for a control replay's source context.
    [[nodiscard]] bool lastPulse() const { return lastPulse_; }
    [[nodiscard]] double lastBpm() const { return lastBpm_; }

    // ADR-901: whether this seek replays any of the project's routes (tests and the log ask).
    [[nodiscard]] bool replaysRoutes() const { return replaysRoutes_; }
    // ADR-3392: whether the pipeline alone, or a source or stem sampled on it, publishes `id` (not a set piece's or a
    // contact's, whose events only the world's own replay has).
    [[nodiscard]] bool rebuildsAlone(signals::SignalId id) const {
        if (id < bus_.size()) {
            return true;
        }
        const auto has = [id](const std::vector<signals::SignalId>& ids) { return std::find(ids.begin(), ids.end(), id) != ids.end(); };
        if (std::any_of(engine_.stemSignals_.begin(), engine_.stemSignals_.end(), [&](const auto& stem) { return has(stem.ids()); }) ||
            std::any_of(engine_.roleSignals_.begin(), engine_.roleSignals_.end(), [&](const auto& role) { return role && has(role->ids()); })) {
            return true;
        }
        const std::string& name = engine_.bus_.info(id).name;
        return std::any_of(engine_.sources_.sources().begin(), engine_.sources_.sources().end(), [&](const auto& source) {
            const auto outputs = source->outputs();
            return source->pureInTime() && std::find(outputs.begin(), outputs.end(), name) != outputs.end();
        });
    }
    // ADR-1998: whether this replay advances `r`'s chain (its source is rebuilt at every step), the engine-shaped bus
    // the last step's routes read (a depth signal's value), and the musical position the step stood at.
    [[nodiscard]] bool replays(const params::ModRoute& r) const { return replaysRoutes_ && replayed(r); }
    [[nodiscard]] const signals::SignalBus& sampling() const { return sampling_; }
    [[nodiscard]] double musicalBeats() const {
        return state_.haveClockBeats ? engine_.meter().beats(state_.clockBeats) : 0.0;
    }

private:
    // Which signals a replayed step can rebuild -- this pipeline's prefix of the engine's bus, and
    // the outputs of every pure-in-time source -- and so which routes can be replayed. Recomputed
    // per seek: routes, sources and the bus all change between seeks.
    void prepareRoutes() {
        // Sources read their parameters' finals, which a play rebuilds from the bases every frame --
        // but only once a frame has run: a value a load or an edit has just set is in the base, and the
        // final still holds the old one. The replay samples the sources, so it (and the landing frame
        // after it) reads the bases, which is what every played frame after the first reads.
        for (params::IParameter* p : engine_.params_.ordered()) {
            if (p->path().starts_with("sources/")) {
                p->resetFinal();
            }
        }
        const signals::SignalBus& live = engine_.bus_;
        samplable_.assign(live.size(), 0);
        for (std::size_t i = 0; i < bus_.size() && i < samplable_.size(); ++i) {
            samplable_[i] = 1;
        }
        std::uint64_t h = 0x7e4c0ffee0dd5eedull;
        const auto mix = [&h](std::uint64_t v) { h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2); };
        const auto bits = [](float f) {
            std::uint32_t u = 0;
            std::memcpy(&u, &f, sizeof u);
            return static_cast<std::uint64_t>(u);
        };
        // ADR-930: a staging beat's event is rebuilt at every replayed step from the entity world's
        // record, which the entity replay has written up to that step (`stagingEventsBefore`), so a
        // route on a set piece's beam is replayed like one on an onset.
        for (const auto& [name, id] : engine_.stagingSignals_) {
            if (id < samplable_.size()) {
                samplable_[id] = 1;
            }
        }
        // ADR-3238: so is a contact's, from the contact log.
        for (const ContactSignalId& signal : engine_.contactSignals_) {
            if (signal.id < samplable_.size()) {
                samplable_[signal.id] = 1;
            }
        }
        if (const scene::Composition* comp = engine_.composition(); comp != nullptr && !engine_.contactSignals_.empty()) {
            mix(comp->contactRulesKey());
        }
        // ADR-1520: the stems are a pure function of the instant (`StemSignals::publishTrack`), so a route on one is
        // replayed like a route on an onset.
        for (const signals::StemSignals& stem : engine_.stemSignals_) {
            for (const signals::SignalId id : stem.ids()) {
                if (id < samplable_.size()) {
                    samplable_[id] = 1;
                }
            }
        }
        // ADR-1630: a role alias is the first active stem of its role, so it is pure in time too.
        for (const auto& alias : engine_.roleSignals_) {
            for (const signals::SignalId id : alias ? alias->ids() : std::vector<signals::SignalId>{}) {
                if (id < samplable_.size()) {
                    samplable_[id] = 1;
                }
            }
        }
        for (const auto& source : engine_.sources_.sources()) {
            if (!source->pureInTime()) {
                continue;
            }
            for (const std::string& name : source->outputs()) {
                if (const auto id = live.find(name); id && *id < samplable_.size()) {
                    samplable_[*id] = 1;
                }
            }
            mix(std::hash<std::string>{}(source->kind() + "/" + source->name() + "/" + source->settingsToJson().dump()));
        }
        replaysRoutes_ = false;
        for (const params::ModRoute& r : engine_.modulator_.routes()) {
            if (!replayed(r)) {
                continue;
            }
            replaysRoutes_ = true;
            mix(std::hash<std::string>{}(r.source));
            mix(std::hash<std::string>{}(r.target));
            mix(static_cast<std::uint64_t>(r.component + 1));
            mix(static_cast<std::uint64_t>(r.polarity));
            const params::ProcessorChain& c = r.chain;
            for (const float f : {c.delayMs, c.gain, c.offset, c.curveAmount, c.clampMin, c.clampMax, c.thresholdLevel,
                                  c.attackMs, c.decayMs, c.envelopeHoldMs, c.envelopeFallPerSecond, c.remapInMin,
                                  c.remapInMax, c.remapOutMin, c.remapOutMax, c.envelopeRefractoryMs,
                                  c.envelopeRearm, c.trendSeconds, c.trendFastMs, c.trendFloor}) {
                mix(bits(f));
            }
            mix(static_cast<std::uint64_t>(c.curve) | (static_cast<std::uint64_t>(c.threshold) << 8u) |
                (static_cast<std::uint64_t>(c.envelope) << 16u) | (c.clampEnabled ? 1ull << 24u : 0u) |
                (c.remapEnabled ? 1ull << 25u : 0u) | (c.integrate ? 1ull << 26u : 0u));
            mix(bits(c.springHz)); // ADR-1041
            mix(bits(c.springDamping));
            mix(bits(c.integrateMin)); // ADR-1161
            mix(bits(c.integrateMax));
            mix(bits(c.normalizeSeconds)); // ADR-1182
            mix(bits(c.normalizeFloor));
            mix(bits(c.normalizeSmoothMs));
        }
        routesKey_ = h;
        if (replaysRoutes_) {
            sampling_ = live; // the engine's layout: every id a route or a source holds is valid on it
        }
    }

    [[nodiscard]] bool replayed(const params::ModRoute& r) const {
        return !r.fromEntity && r.enabled && r.targetParam != nullptr && r.sourceId < samplable_.size() &&
               samplable_[r.sourceId] != 0;
    }

    [[nodiscard]] std::function<bool(const params::ModRoute&)> pick() const {
        return [this](const params::ModRoute& r) { return replayed(r); };
    }

    // One replayed instant for the routes: the pipeline's bus copied onto the engine-shaped scratch
    // bus and the pure sources sampled at the instant (with the beat clock this step left).
    void sampleSources(const FrameTime& time, double bpm, bool pulse) {
        sampling_.clearEvents();
        for (std::size_t i = 0; i < bus_.size() && i < sampling_.size(); ++i) {
            const auto id = static_cast<signals::SignalId>(i);
            if (bus_.event(id)) {
                sampling_.setEvent(id, true, bus_.value(id));
            } else {
                sampling_.set(id, bus_.value(id));
            }
        }
        signals::SourceContext ctx;
        ctx.time = time;
        ctx.audioPosition = time.renderTime;
        ctx.audioDuration = duration_;
        ctx.playing = playing_;
        ctx.beatPhase = static_cast<float>(state_.beatPhase);
        // Exactly as the play path fills it (ADR-896): the musical position in beats, from this
        // replay's own beat clock through the engine's meter.
        ctx.musicalBeats = state_.haveClockBeats ? engine_.meter().beats(state_.clockBeats) : 0.0;
        ctx.tempoBpm = static_cast<float>(bpm);
        ctx.beatEvent = pulse;
        engine_.sources_.sample(sampling_, ctx);
        engine_.publishStems(sampling_, time.deltaTime > 0.0 ? time.renderTime - time.deltaTime : -1.0, time.renderTime);
        // ADR-930: the beats the step before this one entered. With the entity replay driving this
        // (an analysed track) the record holds exactly the steps up to that one; replayed alone after
        // it (`runTo`, no track) it holds the whole replay, and the window picks the same step out.
        for (const signals::SignalId id : engine_.stagingEventsBefore(time.renderTime, time.deltaTime)) {
            sampling_.setEvent(id, true, 1.0f);
        }
        for (const auto& [id, strength] : engine_.contactEventsBefore(time.renderTime, time.deltaTime)) {
            sampling_.setEvent(id, true, strength);
        }
    }

    Engine& engine_;
    SignalClock zero_;
    signals::SignalBus zeroBus_;
    SignalClock state_;
    signals::SignalBus bus_;
    bool playing_ = false;
    double duration_ = 0.0;
    bool started_ = false;
    bool exact_ = true;
    double lastBuilt_ = -1.0;
    bool lastPulse_ = false; // ADR-1168
    double lastBpm_ = 120.0;
    // ADR-901
    std::vector<std::uint8_t> samplable_;
    signals::SignalBus sampling_;
    bool replaysRoutes_ = false;
    bool samplesSources_ = false; // ADR-3392
    std::uint64_t routesKey_ = 0;
};

// ADR-3392: the song's signals for the look pickers, one 60 Hz step after another, on a replay of their own that lives as
// long as the record it feeds.
class Engine::LookSignals final : public LookSongSignals {
public:
    explicit LookSignals(Engine& engine) : engine_(engine) {}

    void restart(bool withSources) override {
        withSources_ = withSources;
        replay_ = std::make_unique<ReplaySignals>(engine_);
        const Finals kept(engine_, true); // `begin` puts the sources' settings on their bases
        replay_->begin(true, engine_.durationSeconds());
        if (withSources) {
            replay_->sourcesAlone();
        } else {
            replay_->withoutRoutes();
        }
        replay_->reset();
    }

    const signals::SignalBus& step(std::uint64_t k) override {
        // The sources read their settings' finals, which are this frame's; the record is every frame's, so it reads the
        // bases.
        const Finals kept(engine_, withSources_);
        replay_->build(static_cast<double>(k) / kLookRate, k == 0 ? 0.0 : 1.0 / kLookRate);
        return withSources_ ? replay_->sampling() : replay_->bus();
    }

    double beats() const override { return replay_->musicalBeats(); }

    bool rebuilds(std::string_view signal) const override {
        const auto id = engine_.bus_.find(std::string(signal));
        if (!id) {
            return false;
        }
        if (signal.starts_with("response.") &&
            std::any_of(engine_.contactFeeds_.begin(), engine_.contactFeeds_.end(), [](const std::string& f) { return !f.empty(); })) {
            return false; // what the world touches drives it, and the world is not rebuilt here
        }
        return ReplaySignals(engine_).rebuildsAlone(*id);
    }

private:
    // The finals of the sources' settings, put on their bases and back.
    class Finals {
    public:
        Finals(Engine& engine, bool on) {
            if (!on) {
                return;
            }
            for (params::IParameter* p : engine.params_.ordered()) {
                if (p->path().starts_with("sources/") || p->path().starts_with("macros/")) {
                    for (std::size_t c = 0; c < p->componentCount(); ++c) {
                        values_.push_back(p->finalComponent(c));
                    }
                    params_.push_back(p);
                    p->resetFinal();
                }
            }
        }
        ~Finals() {
            std::size_t i = 0;
            for (params::IParameter* p : params_) {
                for (std::size_t c = 0; c < p->componentCount(); ++c) {
                    p->setFinalComponent(c, values_[i++]);
                }
            }
        }
        Finals(const Finals&) = delete;
        Finals& operator=(const Finals&) = delete;

    private:
        std::vector<params::IParameter*> params_;
        std::vector<float> values_;
    };

    Engine& engine_;
    std::unique_ptr<ReplaySignals> replay_;
    bool withSources_ = false;
};

bool Engine::seekReplaysSignals() const {
    return mode_ == EngineMode::Offline && track_ && !track_->empty();
}

std::uint64_t Engine::replaySignalKey(bool playing) const {
    std::uint64_t h = 0x51a7c0ffee5eedull;
    const auto mix = [&h](std::uint64_t v) { h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2); };
    const auto bits = [](double d) {
        std::uint64_t u = 0;
        std::memcpy(&u, &d, sizeof u);
        return u;
    };
    mix(audioRevision_); // bumped by every install of audio, which is every new track
    mix(track_ ? track_->frames().size() : 0u);
    mix(tempoOverride_.available ? 1u : 0u);
    mix(bits(tempoOverride_.available ? tempoOverride_.bpm : 0.0));
    mix(bits(beatAnchor_.value_or(-1.0))); // ADR-1783
    mix(embeddedTempo_.available ? 1u : 0u);
    mix(bits(embeddedTempo_.available ? embeddedTempo_.bpm : 0.0));
    mix(bits(durationSeconds()));
    // ADR-896: the meter every bar, phrase and section on the bus is divided by.
    const analysis::Meter m = meter();
    mix(static_cast<std::uint64_t>(m.beatsPerBar));
    mix(static_cast<std::uint64_t>(m.phraseBars));
    mix(static_cast<std::uint64_t>(m.sectionPhrases));
    mix(static_cast<std::uint64_t>(static_cast<std::int64_t>(m.downbeat)));
    // ADR-899: section.* reads the section timeline.
    for (const song::Section& section : sequence_.sectionTimeline.sections) {
        mix(bits(section.startSeconds));
        mix(bits(section.endSeconds));
        mix(bits(static_cast<double>(section.energy)));
    }
    mix(sonic_ ? sonic_->key() : 0u); // ADR-1020: sonic.*, timbre.*, notes.*
    mix(stemsRevision_); // ADR-1520: stem.<key>.*
    mix(feedsRevision_); // ADR-1580/1581: the grid and the response feed
    mix(playing ? 1u : 0u);
    return h;
}

Engine::MeterSettings Engine::meterSettings() const {
    // The parameters when they are registered -- they are what the Parameters panel edits and what
    // the project file restores -- and the held values in the moment between a parameter-set clear
    // and the re-registration.
    MeterSettings out = meterSettings_;
    if (bar1BeatParam_ != nullptr) {
        out.bar1Beat = bar1BeatParam_->base();
    }
    if (phraseBarsParam_ != nullptr) {
        out.phraseBars = phraseBarsParam_->base();
    }
    if (sectionPhrasesParam_ != nullptr) {
        out.sectionPhrases = sectionPhrasesParam_->base();
    }
    return out;
}

void Engine::setMeterSettings(const MeterSettings& settings) {
    meterSettings_ = settings;
    if (bar1BeatParam_ != nullptr) {
        bar1BeatParam_->setBase(settings.bar1Beat);
    }
    if (phraseBarsParam_ != nullptr) {
        phraseBarsParam_->setBase(settings.phraseBars);
    }
    if (sectionPhrasesParam_ != nullptr) {
        sectionPhrasesParam_->setBase(settings.sectionPhrases);
    }
    refreshTransport(); // the bars readout counts from bar 1
}

void Engine::registerMeterParameters() {
    // ADR-896: the meter's three settings, exposed where an artist looks for settings -- the
    // Parameters panel's "music" group, "meter" section -- with labels that say what each one does
    // and what its "detect" value is. Not modulatable: a bar line that moved with the audio would
    // be no bar line at all.
    const params::ParamFlags flags{.exposed = true, .modulatable = false, .serialized = true};
    const MeterSettings held = meterSettings_;
    if (params_.find(kBar1BeatPath) == nullptr) {
        bar1BeatParam_ = &params_.add(params::ParamDesc<int>{.path = kBar1BeatPath,
                                                            .defaultValue = -1,
                                                            .hardMin = -1,
                                                            .hardMax = 63,
                                                            .label = "bar 1 starts on beat (-1 = detect)",
                                                            .flags = flags});
        bar1BeatParam_->setBase(held.bar1Beat);
    }
    if (params_.find(kPhraseBarsPath) == nullptr) {
        phraseBarsParam_ = &params_.add(params::ParamDesc<int>{.path = kPhraseBarsPath,
                                                              .defaultValue = 0,
                                                              .hardMin = 0,
                                                              .hardMax = 64,
                                                              .label = "bars per phrase (0 = detect)",
                                                              .flags = flags});
        phraseBarsParam_->setBase(held.phraseBars);
    }
    if (params_.find(kSectionPhrasesPath) == nullptr) {
        sectionPhrasesParam_ = &params_.add(params::ParamDesc<int>{.path = kSectionPhrasesPath,
                                                                  .defaultValue = 4,
                                                                  .hardMin = 1,
                                                                  .hardMax = 64,
                                                                  .label = "phrases per section",
                                                                  .flags = flags});
        sectionPhrasesParam_->setBase(held.sectionPhrases);
    }
}

analysis::Meter Engine::meter() const { return resolveMeter(nullptr); }

Engine::MeterSource Engine::meterSource() const {
    MeterSource source;
    static_cast<void>(resolveMeter(&source));
    return source;
}

analysis::Meter Engine::resolveMeter(MeterSource* source) const {
    const MeterSettings settings = meterSettings();
    analysis::Meter m;
    m.sectionPhrases = settings.sectionPhrases;
    // ADR-1581: the estimate made on the beat clock's grid (the mix's, or the beat feed's stem's).
    const analysis::MeterEstimate* estimate = grid_.meter.valid ? &grid_.meter : nullptr;
    MeterSource from;
    // A MIDI clock's beat 0 is its own downbeat: the analysis's estimate is about tracked beats and
    // says nothing about it. A pinned offset is the person's word and applies to either clock.
    if (settings.bar1Beat >= 0) {
        m.downbeat = settings.bar1Beat;
    } else if (estimate != nullptr && !midiClockActive_) {
        m.downbeat = estimate->downbeat;
        from.downbeatDetected = true;
        from.downbeatConfidence = estimate->downbeatConfidence;
    }
    // ADR-3204: the stored beats per bar. Not under a MIDI clock, whose beat 0 and bar length are its own.
    if (grid_.beatsPerBar > 0 && !midiClockActive_) {
        m.beatsPerBar = grid_.beatsPerBar;
    }
    if (settings.phraseBars > 0) {
        m.phraseBars = settings.phraseBars;
    } else if (estimate != nullptr && estimate->phraseBars > 0) {
        m.phraseBars = estimate->phraseBars;
        from.phraseDetected = true;
    }
    if (source != nullptr) {
        *source = from;
    }
    return m.sanitized();
}

const char* tempoSourceName(TempoSource source) {
    return source == TempoSource::MidiClock ? "midi" : "analysis";
}

std::optional<TempoSource> tempoSourceFromName(std::string_view name) {
    if (name == "analysis") {
        return TempoSource::Analysis;
    }
    if (name == "midi" || name == "midiClock" || name == "midi-clock") {
        return TempoSource::MidiClock;
    }
    return std::nullopt;
}

Engine::Engine(EngineMode mode)
    : mode_(mode), shaderLayers_(params_),
      timePolicy_(mode == EngineMode::Offline ? TimePolicy::Offline : TimePolicy::StoppedAmbient) {
    contactScans_ = std::make_shared<ContactScans>();
    offlineWorker_ = std::make_unique<OfflineWorker>();
    // Generators that scenes can name (ADR-175). Registering here rather than from a static
    // initialiser keeps the order explicit and keeps `scene` free of any knowledge of what a
    // mushroom is; re-registering a name is defined to replace it, so calling this per Engine is
    // harmless. The registry is locked (CA-001): the Director builds Engines on worker threads while
    // this one runs. Not `std::call_once`: tests `clearGenerators()`, and the next Engine has to put
    // them back.
    organism::registerMushroomGenerator();
    scene::registerTreeGenerator();
    ensureControlSource();
    // First on the bus, and in the one order a seek replay's bus also uses (ADR-870).
    declareFrameSignals(bus_, audioSignals_, timeSignals_, clock_.music, clock_.sonic);
    liveSonic_.declare(bus_); // ADR-1025: the same ids (declaring is idempotent)
    harmonyKeys_.declare(bus_);
    stateProgressSignal_ = bus_.declare("state.progress");
    params::HarmonyPalette::declare(bus_); // ADR-3397
    stateIndexSignal_ = bus_.declare("state.index", 0.0f, 64.0f);
    sources_.attach(bus_, params_);
    postParams_ = scene::registerPostParameters(params_, post_);
    temporalParams_ = scene::registerTemporalParameters(params_, temporal_);
    cameraParams_ = scene::registerCameraParameters(params_, lens_, exposure_, focus_);
    installController(std::make_unique<scene::OrbScene>(params_, modulator_));
    if (mode_ == EngineMode::Live) {
        player_ = std::make_unique<audio::AudioPlayer>();
    }
}

// ---- control source, tempo and the scene controller -------------------------------------------

std::string Engine::midiSceneKey() const {
    if (composition() != nullptr) {
        return compositionPath_.empty() ? std::string("inline") : compositionPath_.filename().string();
    }
    if (const auto* gltf = dynamic_cast<const scene::GltfScene*>(controller_.get()); gltf != nullptr) {
        return gltf->path().filename().string();
    }
    return "orb";
}

void Engine::ensureControlSource() {
    auto* existing = sources_.find("control", "control");
    if (existing == nullptr) {
        existing = &sources_.add(std::make_unique<signals::ControlSource>("control"));
    }
    auto* control = dynamic_cast<signals::ControlSource*>(existing);
    for (const auto& channel : controlHub_.map().channels()) {
        control->addChannel(channel.name, channel.event);
        if (channel.bound) {
            control->setEventChannel(channel.name, channel.event); // ADR-3321: a saved kind may be wrong
        }
        if (!channel.event) {
            control->setRest(channel.name, channel.rest); // ADR-1612 (0 when undeclared: as before)
        }
    }
}

signals::ControlSource& Engine::controlSource() {
    ensureControlSource();
    return *dynamic_cast<signals::ControlSource*>(sources_.find("control", "control"));
}

void Engine::setTempoSource(TempoSource source) {
    if (source == tempoSource_) {
        return;
    }
    tempoSource_ = source;
    // Re-sync the extrapolated beat clock from whichever source is now in charge.
    clock_.beatPhase = 0.0;
    clock_.lastAnalysisBeatCount = 0;
    log::info("tempo source: {}", tempoSourceName(source));
}

void Engine::installController(std::unique_ptr<scene::SceneController> controller) {
    controller_ = std::move(controller);
    ++sceneGeneration_;
    // ADR-825: an offline engine waits for a baked motion database rather than rendering the frames
    // a load happened to take with the body on its clips. A live one does not wait.
    if (auto* comp = dynamic_cast<scene::Composition*>(controller_.get()); comp != nullptr) {
        comp->setBlockingMotionLoads(mode_ == EngineMode::Offline);
        comp->setRunWrites(&runWrites_);
        comp->setSeekForRender(mode_ == EngineMode::Offline);
    }
    // Live only. An expensive procedural regeneration is allowed to wait for the slider driving it
    // to stop moving, rather than taking the frame away from the editor on every frame of a drag
    // (see Composition::setInteractiveRebuildBudget). Offline never sets it, because the deferral
    // reads a wall clock and a wall clock must not decide what a deterministic render contains.
    //
    // The budget is the cost above which an object is treated as expensive. Two milliseconds:
    // comfortably below a 60 Hz frame's share, comfortably above the cost of a procedural small
    // enough that deferring it would only add latency.
    if (mode_ == EngineMode::Live) {
        if (auto* comp = composition()) {
            comp->setInteractiveRebuildBudget(2.0);
        }
        // The same decision for the playhead, for the same reason and with the same restriction to
        // Live. `AVGEN_NO_SEEK_DEFERRAL=1` turns it off, so the before and after stay runnable out
        // of one binary rather than out of two builds that no longer both exist -- the same reason
        // AVGEN_LEGACY_PROCGEN, AVGEN_SCATTER_WORKERS and AVGEN_NO_TERRAIN_CACHE exist. Without
        // that switch an A/B of this change would have to compare two process runs, which §3 of
        // docs/application-performance.md forbids on a machine whose load average moves from 3 to 44
        // inside one session.
        static const bool noSeekDeferral = std::getenv("AVGEN_NO_SEEK_DEFERRAL") != nullptr;
        setInteractiveSeekBudget(noSeekDeferral ? 0.0 : 2.0);
        // And the ceiling on what one seek's re-simulation may cost, in the unit it is paid in:
        // steps x bodies (ADR-273). Live only, for the same reason -- a deterministic render wants
        // the whole ninety seconds whatever it costs, because nobody is sitting waiting for it.
        //
        // **It is a cast-size ceiling, not a latency dial, and the measurement is why.** Shortening
        // Glowmere's window does not cost a character a little accumulated history; it puts the
        // cast somewhere else entirely. Measured, at t = 90 s on the authored scene: a 45 s window
        // moves a body 195.4 m from where the full replay puts it, and a 22 s window 240.7 m. A
        // faster seek that draws a different frame is not a faster seek (ADR-182), so this may not
        // be set low enough to bite on a scene that is currently getting a correct answer.
        //
        // ADR-700 retired the window: a seek now resumes from the nearest checkpoint, and this
        // ceiling bounds the replay *from* it -- in practice only a first scrub, before the
        // checkpoints exist, can reach it, and past it the seek falls back to the window and
        // reports itself inexact. The default rose to `SeekBudget::kEditorBodySteps` (400,000)
        // so that first scrub of the Glowmere multicam, 257,982 body-steps to its last frame, is
        // exact. The history of the number, for the record:
        //
        // 180,000 is the whole ninety seconds for any scene with up to thirty-three bodies that
        // need it -- Glowmere's twenty-two deep bodies cost 118,801, so it keeps its exact frame --
        // and it shrinks from there. What it is actually for is the case ADR-267 called the
        // blocker: two hundred and fifty autonomous characters, where one timeline click took
        // 402 s measured here and 594 s in ADR-267, and where the alternative to a shorter window
        // is not a better frame but an editor nobody can use.
        //
        // AVGEN_SEEK_BODY_STEPS overrides it (0 = no ceiling) so the before and after stay runnable
        // out of one binary.
        if (const char* budget = std::getenv("AVGEN_SEEK_BODY_STEPS")) {
            seekBodyStepBudget_ = std::strtoull(budget, nullptr, 10);
        } else {
            // ADR-700: raised with the window's retirement; see `SeekBudget::kEditorBodySteps`.
            seekBodyStepBudget_ = entity::SeekBudget::kEditorBodySteps;
        }
    }
    // AVGEN_LEGACY_PROCGEN=1 restores the pre-ADR-233 double generation, in *any* mode, for one
    // purpose: so that a headless capture can be taken both ways out of the same binary and the
    // two compared byte for byte. A switch that only the live editor could reach would leave the
    // determinism claim resting on two builds that no longer both exist -- the same reason
    // AVGEN_SCATTER_WORKERS and AVGEN_NO_TERRAIN_CACHE exist. Unset, which is every ordinary run,
    // nothing here happens.
    if (const char* legacy = std::getenv("AVGEN_LEGACY_PROCGEN");
        legacy != nullptr && std::string_view(legacy) == "1") {
        if (auto* comp = composition()) {
            comp->setLegacyProceduralGeneration(true);
            log::warn("AVGEN_LEGACY_PROCGEN=1: procedurals generate twice per frame (the pre-ADR-233 path)");
        }
    }
    // Scene swaps clear the parameter set, so sources, post settings and shader layers must
    // re-register. Post parameters keep their current base values (post_ holds them).
    ensureControlSource();
    sources_.attach(bus_, params_);
    if (!palette_.empty()) {
        palette_.attach(params_); // ADR-1043
    }
    if (!harmony_.empty()) {
        harmony_.attach(params_); // ADR-3397
    }
    lookPickers_.attach(params_); // ADR-3392
    if (params_.find("audio/inputGain") == nullptr) {
        inputGain_ = &params_.add(params::ParamDesc<float>{.path = "audio/inputGain",
                                                            .defaultValue = 1.0f,
                                                            .hardMin = 0.0f,
                                                            .hardMax = 8.0f,
                                                            .softMin = 0.0f,
                                                            .softMax = 4.0f});
    }
    registerMeterParameters(); // ADR-896
    syncResponseControls(); // ADR-3357: before anything puts saved values back or looks for what a route is aimed at
    if (params_.find("post/bloom/intensity") == nullptr) {
        scene::PostSettings keep = post_;
        postParams_ = scene::registerPostParameters(params_, keep);
    }
    if (params_.find("temporal/echo/enabled") == nullptr) {
        const scene::TemporalSettings keep = temporal_;
        temporalParams_ = scene::registerTemporalParameters(params_, keep);
    }
    if (params_.find("camera/lens/focalLength") == nullptr) {
        const scene::LensSettings keepLens = lens_;
        const scene::ExposureSettings keepExposure = exposure_;
        const scene::FocusSettings keepFocus = focus_;
        cameraParams_ = scene::registerCameraParameters(params_, keepLens, keepExposure, keepFocus);
    }
    // ADR-702: the scene's effects -- every owner's, one list -- and the `fx/<id>/...` parameters
    // that make every number on them automatable, keyable and modulatable. The authored set is
    // copied off the composition rather than read through it per frame, because the live set is
    // what modulation writes to and a composition's authored values must survive being modulated.
    //
    // Unregistered first and unconditionally: a scene swap replaces the cast of effects, and a
    // registrar that only ever adds leaves the previous scene's paths behind for a route to bind to.
    timeline_.unbind();
    world::unregisterEffectParameters(params_, effectParams_);
    effects_.clear();
    if (const auto* comp = composition()) {
        effects_ = comp->effects();
    }
    installEffects();
    resetCameraState();
    shaderLayers_.reattach();
    // The composition's layer parameters (ADR-083), with everything else that has to survive a
    // scene swap -- and before rebind(), because a timeline track naming a parameter that does not
    // exist yet binds to nothing and then does nothing, quietly (ADR-075, ADR-080).
    layers_.detach();
    layers_.attach(params_);
    addDefaultPostRoutes();
    rebind();
    modulator_.resetState();
    // A scene swap cleared the parameter set, so every track the sequence baked is now bound to
    // nothing -- including the ones naming nodes the new scene does have. Re-installing is the only
    // thing that fixes that, and it is what makes "open a project, then swap its scene" behave.
    if (hasSequence()) {
        if (auto r = installSequence(); !r) {
            log::warn("sequence: {}", r.error().message);
            noteBindingProblem(r.error().message);
        }
    }
}

// ---- the cinematic sequence (ADR-089) --------------------------------------------------------

Result<seq::InstallReport> Engine::setSequence(seq::Sequence sequence) {
    sequence_ = std::move(sequence);
    return installSequence();
}

Result<seq::InstallReport> Engine::installSequence() {
    ++sequenceRevision_; // ADR-2900
    // The sink is built fresh each time and owns nothing between calls: what identifies a
    // sequencer layer is its name, which survives in the stack, not a handle held here.
    seq::CompositionLayerSink sink(layers_, &params_);

    // What a camera behaviour's `clearance` measures against. Supplied here because this is the
    // layer that knows there is a world: `seq/` asks how high the ground is and does not learn what
    // terrain is (see `BakeOptions::groundHeightAt`).
    //
    // `surfaceAt` rather than `heightAt`, so a chase following someone along a shoreline does not
    // dive through the lake on its way -- a shot from under water is a decision, not a side effect.
    // Null when the scene has no terrain, which the bake reports rather than silently ignoring.
    seq::BakeOptions options;
    options.meter = meter(); // ADR-896: the sequence's Bar and Beat events count with the bus
    if (scene::Composition* comp = composition()) {
        if (const world::TerrainQuery ground = comp->terrainQuery(); ground.valid()) {
            options.groundHeightAt = [ground](float x, float z) {
                return ground.surfaceAt(glm::vec2(x, z));
            };
        }
    }
    // ADR-758: an actor on a node an entity drives is a scripted performance. It moves the ENTITY
    // (a director motion for its span) instead of baking tracks onto the node, where they would be
    // summed with the entity's own travel and pin the node for the whole film.
    // Which entity each performer actor holds, found before the bake (which must skip their tracks)
    // and turned into performers after it (ADR-820: the clip schedule the install resolves decides
    // where the sequencer owns the rig).
    struct Performing {
        const seq::Actor* actor = nullptr;
        std::string entity;
        float blend = 0.25f; // the body's own, for what a performance hands back (ADR-3280)
    };
    std::vector<Performing> performing;
    if (scene::Composition* comp = composition()) {
        for (const seq::Actor& actor : sequence_.actors) {
            const std::string node = actor.nodeName();
            const auto desc = std::find_if(comp->entities().begin(), comp->entities().end(), [&](const entity::EntityDesc& d) {
                return (d.node.empty() ? d.name : d.node) == node;
            });
            if (desc == comp->entities().end()) {
                continue;
            }
            options.performerNodes.push_back(node);
            performing.push_back({&actor, desc->name, desc->gait.blend});
        }
    }
    auto report = seq::install(sequence_, timeline_, params_, sink, sequenceTargets_, options);
    // Recorded whether or not the install succeeded: a failed one retried every frame for a meter
    // it already tried would only repeat its error.
    installedMeter_ = options.meter;
    installedEventsUseMeter_ = std::any_of(sequence_.events.begin(), sequence_.events.end(), [](const seq::SequenceEvent& e) {
        return e.when.kind == seq::TriggerKind::Beat || e.when.kind == seq::TriggerKind::Bar;
    });
    if (scene::Composition* comp = composition()) {
        std::vector<scene::Composition::Performer> performers;
        if (report) {
            for (const auto& [actor, entityName, blend] : performing) {
                if (auto performer = seq::performerFor(*actor, entityName, options.groundHeightAt,
                                                       report->events.clips,
                                                       seq::clipLookupFor(*comp, actor->nodeName()), blend)) {
                    performers.push_back(std::move(*performer));
                }
            }
        }
        comp->setPerformers(std::move(performers));
        comp->setPlannedContacts(report ? seq::plannedContacts(sequence_, report->events.clips, *comp) : std::vector<contact::Plan>{});
        std::vector<contact::ShotSpan> shots;
        for (const seq::Shot& shot : sequence_.shots) {
            shots.push_back({shot.name, shot.startSeconds, shot.endSeconds()});
        }
        comp->setContactShots(std::move(shots));
    }
    if (!report) {
        // The install left the timeline consistent (old tracks gone) even when the bake failed, so
        // forget the targets: there is nothing left for the next install to erase.
        sequenceTargets_.clear();
        sequenceReport_ = seq::InstallReport{};
        sequenceEvents_.clear();
        firedEvents_.clear();
        directedEvents_.clear();
        if (scene::Composition* comp = composition()) {
            comp->setDirectives({}); // ADR-824: nothing installed, nothing scheduled
        }
        return report;
    }
    sequenceTargets_ = report->targets;
    sequenceReport_ = *report;
    installDirectives(); // ADR-824
    // The dispatcher copies the events, so an editor may keep editing `sequence().events` between
    // installs without the running frame reading a reallocated vector.
    sequenceEvents_.setEvents(sequence_.events, sequenceReport_.events);
    sequenceEvents_.reset(timelineClock_.seconds);
    firedEvents_.clear();
    refreshTransport(); // a bake can lengthen or shorten the piece
    for (const std::string& warning : report->warnings) {
        noteBindingProblem(warning);
    }
    log::info("sequence '{}': {} shot(s), {} actor(s), {} overlay cue(s) -> {} track(s), {} key(s), "
              "{} layer(s){}",
              sequence_.name, sequence_.shots.size(), sequence_.actors.size(),
              sequence_.overlays.size(), report->trackCount, report->keyCount,
              report->layersRealised,
              report->unresolved.empty()
                  ? std::string{}
                  : fmt::format(", {} unresolved target(s)", report->unresolved.size()));
    return report;
}

// ADR-824: every scheduled section action whose verb this engine knows and whose subject is an entity
// here becomes a composition directive -- applied at its second on a play and in a seek's replay --
// and leaves `applySectionActions`, which would otherwise give the same order again. Verbs a host
// owns, and subjects nothing here is called, stay with `firedEvents()` exactly as before.
void Engine::installDirectives() {
    directedEvents_.clear();
    scene::Composition* comp = composition();
    if (comp == nullptr) {
        return;
    }
    std::vector<scene::Composition::Directive> directives;
    for (const seq::Firing& firing : sequenceReport_.events.dispatches) {
        if (firing.eventIndex >= sequence_.events.size()) {
            continue;
        }
        const seq::SequenceEvent& event = sequence_.events[firing.eventIndex];
        scene::Composition::Directive d;
        d.timeSeconds = firing.timeSeconds;
        if (event.what.kind == seq::EventActionKind::CharacterGoal) {
            // ADR-828 (F7): a goal for the character's `goal` considerer, from this second.
            if (event.what.target.empty() || comp->entityWorld().find(event.what.target) == nullptr) {
                continue;
            }
            d.entity = event.what.target;
            d.goal = true;
            d.goalSpec.subject = event.what.value;
            d.goalSpec.affordance = event.what.argument;
            d.goalSpec.until = event.what.seconds;
            d.goalSpec.intent = event.what.goal.intent;
            d.goalSpec.activity = event.what.goal.activity;
            d.goalSpec.approach = event.what.goal.approach;
            d.goalSpec.dwell = event.what.goal.dwell;
        } else if (event.what.kind == seq::EventActionKind::EntityAction) {
            auto directed = seq::actionFromEvent(event.what.target, event.what.value, event.what.argument);
            if (!directed || comp->entityWorld().find(directed->entity) == nullptr) {
                continue;
            }
            d.entity = directed->entity;
            d.release = directed->release;
            d.goal = directed->goal;
            d.goalSpec.subject = directed->goalSubject;
            d.goalSpec.affordance = directed->goalAffordance;
            if (!directed->release && !directed->goal) {
                d.actions.push_back(directed->action);
            }
        } else {
            continue;
        }
        std::uint64_t h = 1469598103934665603ULL;
        for (const char c : event.toJson().dump() + fmt::format("|{}|{}", firing.timeSeconds, firing.eventIndex)) {
            h ^= static_cast<unsigned char>(c);
            h *= 1099511628211ULL;
        }
        d.signature = h;
        directives.push_back(std::move(d));
        directedEvents_.insert(firing.eventIndex);
    }
    comp->setDirectives(std::move(directives));
}

// ADR-828 (Phase D §26): a character's named completions -- an action's `onComplete`, a goal's
// `goal.arrived` and `goal.done` -- posted to the sequence's live triggers as `ActionComplete`, the
// event's name as the trigger's name and the entity as its subject. So "when Rook arrives" is a
// sequence event `{when: actionComplete, name: "goal.arrived", subject: "rook"}`, and the Director's
// `rook.goal.arrived` is that pair. Nothing posted before this: `ActionComplete` had no producer.
//
// Posted from the step's own record (`EntityWorld::actionEvents`), at the simulation second the
// action completed. The step raises the same events in a seek's replay (as world events), so a
// recording that samples a play and a replay of the same film sees the same names at the same times;
// the dispatcher itself follows ADR-098 on a seek (a live event is not re-fired by a scrub).
void Engine::postCharacterEvents() {
    const scene::Composition* comp = composition();
    if (comp == nullptr) {
        return;
    }
    const entity::EntityWorld& world = comp->entityWorld();
    for (const entity::ActionEvent& e : world.actionEvents()) {
        if (e.result != entity::ActionResult::Completed) {
            continue;
        }
        if (!e.event.empty()) {
            sequenceEvents_.post(seq::TriggerSignal{seq::TriggerKind::ActionComplete, e.event, e.entity, e.time});
        }
        // ADR-832: an interaction says it finished by its own name, "prop.verb", with nothing
        // authored on the action -- "when Rook has sat on the stump" is `{interactionComplete,
        // "stump.sit", "rook"}`.
        if (!e.interaction.empty()) {
            sequenceEvents_.post(
                seq::TriggerSignal{seq::TriggerKind::InteractionComplete, e.interaction, e.entity, e.time});
        }
    }
    // ADR-832: the field pass's edges, by the field's name and the entity's. `TriggerEvent` was
    // recorded for "whoever wants edges" and nobody read it until now.
    const auto& fields = world.fields();
    const auto& entities = world.entities();
    for (const entity::TriggerEvent& t : world.triggerEvents()) {
        if (t.field >= fields.size() || t.entity >= entities.size()) {
            continue;
        }
        sequenceEvents_.post(seq::TriggerSignal{t.enter ? seq::TriggerKind::VolumeEnter : seq::TriggerKind::VolumeExit,
                                                fields[t.field].name, entities[t.entity]->name(), t.time});
    }
}

void Engine::clearSequence() {
    ++sequenceRevision_; // ADR-2900
    if (scene::Composition* comp = composition()) {
        comp->setPerformers({}); // ADR-758: no sequence, no performances
        comp->setPlannedContacts({});
        comp->setContactShots({});
        comp->setDirectives({}); // ADR-824: and no scheduled orders
    }
    directedEvents_.clear();
    seq::CompositionLayerSink sink(layers_, &params_);
    seq::uninstall(timeline_, params_, sink, sequenceTargets_);
    sequenceTargets_.clear();
    sequenceReport_ = seq::InstallReport{};
    installedEventsUseMeter_ = false;
    sequenceEvents_.clear();
    firedEvents_.clear();
    sequence_ = seq::Sequence{};
    refreshTransport();
}

void Engine::removeLayerParameters() {
    timeline_.unbind(); // the tracks hold pointers into the set these are about to leave
    for (const auto& layer : layers_.layers()) {
        layers_.removeParameters(params_, *layer);
    }
    layers_.detach();
}

void Engine::refreshLayerParameters() {
    layers_.attach(params_);
    rebind();
}

// ---- cameras, layers and the routes a scene gets for free -------------------------------------

scene::ActiveCameraState Engine::activeCamera() const {
    if (const auto* comp = dynamic_cast<const scene::Composition*>(controller_.get()); comp != nullptr) {
        return comp->activeCamera();
    }
    // No composition: the orb scene and a glTF scene each have exactly one camera and no director,
    // so the honest answer is the main camera, unclaimed. Reported rather than left empty, because a
    // consumer asking "which camera" must never have to distinguish "none" from "not applicable".
    return scene::ActiveCameraState{};
}

std::vector<std::string> Engine::cameraNames() const {
    std::vector<std::string> out;
    if (const scene::Composition* comp = composition()) {
        for (const scene::CameraRig& rig : comp->cameraDirection().cameras) {
            out.push_back(rig.name.empty() ? rig.slug : rig.name);
        }
    }
    return out;
}

Result<void> Engine::pinCamera(const RenderCamera& camera, double rangeStartSeconds, double rangeDurationSeconds) {
    scene::Composition* comp = composition();
    cameraMove_.reset();
    if (camera.film()) {
        if (comp != nullptr) {
            comp->setViewportView({});
        }
        return {};
    }
    if (comp == nullptr) {
        return fail("{} needs a composition: this scene has one camera and no named ones",
                    describeRenderCamera(camera));
    }
    if (camera.kind == RenderCamera::Kind::Move) {
        // The first frame's pose now (the editor viewpoint is seeded, so a frame drawn before the first update is
        // already in the move), the rest per frame in updateImpl.
        cameraMove_ = CameraMoveRun{camera.move, rangeStartSeconds, std::max(0.0, rangeDurationSeconds)};
        comp->setEditorCamera(scene::evaluateCameraMove(camera.move, 0.0, cameraMove_->durationSeconds));
        comp->setViewportView({scene::ViewportCamera::Editor, scene::kNoCamera});
        return {};
    }
    if (camera.kind == RenderCamera::Kind::Pose) {
        scene::CameraPose pose;
        pose.position = glm::vec3(camera.eye[0], camera.eye[1], camera.eye[2]);
        pose.target = glm::vec3(camera.aim[0], camera.aim[1], camera.aim[2]);
        pose.fovDegrees = camera.fovDegrees; // 0: the film's own field of view (Composition::applyViewportView)
        pose.focalLength = 0.0f;
        comp->setEditorCamera(pose);
        comp->setViewportView({scene::ViewportCamera::Editor, scene::kNoCamera});
        return {};
    }
    const scene::CameraDirection& direction = comp->cameraDirection();
    const scene::CameraRig* rig = direction.findByName(camera.name);
    if (rig == nullptr) {
        for (const scene::CameraRig& r : direction.cameras) {
            if (r.slug == camera.name) {
                rig = &r;
                break;
            }
        }
    }
    if (rig == nullptr) {
        std::string names;
        for (const std::string& n : cameraNames()) {
            names += (names.empty() ? "'" : ", '") + n + "'";
        }
        return fail("no camera named '{}' in this project; its cameras are {}", camera.name, names);
    }
    comp->setViewportView({scene::ViewportCamera::Through, rig->id});
    return {};
}

Result<void> Engine::setCameraDirection(scene::CameraDirection direction) {
    auto* comp = composition();
    if (comp == nullptr) {
        return fail("this scene has no composition, so it has no camera collection");
    }
    // The slugs that are going away, worked out before the swap. A camera that is deleted must take
    // its parameters and its automation with it: parameters left behind would be saved into the
    // project for ever and tracks left behind would sit unbound, which is precisely the "a target
    // nobody reads" failure ADR-242 is about.
    std::vector<std::string> departing;
    for (const scene::CameraRig& was : comp->cameraDirection().cameras) {
        if (was.id == scene::kMainCamera || was.slug.empty()) {
            continue;
        }
        const bool kept = std::ranges::any_of(direction.cameras, [&](const scene::CameraRig& now) {
            return now.slug == was.slug;
        });
        if (!kept) {
            departing.push_back("cameras/" + was.slug + "/");
        }
    }
    // Unbind first: a track holding a raw `IParameter*` into a parameter that is about to be removed
    // is a dangling pointer the moment it is. The same order `removeLayer` uses.
    timeline_.unbind();
    if (auto ok = comp->setCameraDirection(std::move(direction)); !ok) {
        (void)timeline_.bind(params_);
        return ok;
    }
    if (!departing.empty()) {
        auto& tracks = timeline_.tracks();
        std::erase_if(tracks, [&](const params::Track& track) {
            return std::ranges::any_of(departing, [&](const std::string& prefix) {
                return track.target.starts_with(prefix);
            });
        });
        std::vector<std::string> doomed;
        for (const params::IParameter* param : params_.ordered()) {
            if (std::ranges::any_of(departing,
                                    [&](const std::string& prefix) { return param->path().starts_with(prefix); })) {
                doomed.push_back(param->path());
            }
        }
        for (const std::string& path : doomed) {
            params_.remove(path);
        }
    }
    rebind();
    return {};
}

// ---- staging (ADR-929) ----------------------------------------------------------------------------

stage::StagingDesc Engine::capturedStaging() const {
    const scene::Composition* comp = composition();
    if (comp == nullptr) {
        return {};
    }
    stage::StagingDesc desc = comp->staging();
    const std::string& prefix = comp->director().prefix();
    for (stage::ScenarioDesc& scenario : desc.scenarios) {
        for (stage::ScenarioParam& p : scenario.params) {
            if (const params::IParameter* param = params_.find(prefix + scenario.name + "/" + p.name);
                param != nullptr && param->componentCount() == 1) {
                p.value = param->baseComponent(0);
            }
        }
    }
    return desc;
}

Result<void> Engine::setStaging(stage::StagingDesc staging) {
    scene::Composition* comp = composition();
    if (comp == nullptr) {
        return fail("this scene has no composition, so it has no staging");
    }
    // Validated on a scratch director first: `Composition::setStaging` stores the description before
    // its director accepts it, so a refusal there would leave the two disagreeing.
    {
        stage::Staging probe;
        if (auto ok = probe.setDesc(staging); !ok) {
            return ok;
        }
    }
    // The scenarios' parameters are about to be removed and re-added: nothing may hold a pointer.
    timeline_.unbind();
    if (auto ok = comp->setStaging(std::move(staging)); !ok) {
        rebind();
        return ok;
    }
    rebind(); // and declares the new scenarios' beats on the bus (ADR-930)
    // A director handed scenarios it has not run is at their top, not where a play from zero would
    // have it at this second. The replay puts it there (ADR-671); in the live editor the seek is
    // deferred to the next frame like any other, and everywhere else it happens now.
    requestSeek(timelineClock_.seconds, false);
    return {};
}

// ADR-930: every beat of every scenario is a bus event, "<scenario>/<beat>". Declared here, before
// `rebind` resolves the routes, so a route whose source is a set piece's beam binds on load. Each is
// labelled in the words the Modulation panel's source picker shows beside it (the owner's rule: a
// source is found by what it is), so "setpiece/field/beam" reads "UFO set piece 'field': beam".
void Engine::declareStagingSignals() {
    stagingSignals_.clear();
    const scene::Composition* comp = composition();
    if (comp == nullptr) {
        return;
    }
    for (const stage::ScenarioDesc& scenario : comp->staging().scenarios) {
        const std::string id = stage::setPieceIdOf(scenario.name);
        for (const stage::BeatDesc& beat : scenario.beats) {
            std::string name = scenario.name + "/" + beat.name;
            const signals::SignalId signal = bus_.declare(name, 0.0f, 1.0f, true);
            bus_.setLabel(signal, id.empty() ? fmt::format("scenario '{}': {}", scenario.name, beat.name)
                                             : fmt::format("UFO set piece '{}': {}", id, beat.name));
            stagingSignals_.emplace_back(std::move(name), signal);
        }
    }
}

// The staging beats one step raised, as bus ids: every world event named "<scenario>/<beat>" stamped
// at the instant `step` before `renderTime`. The window is [renderTime - step, renderTime) with a
// microsecond of float noise either side (instants are computed as `i / fps`): a beat entered by the
// step at `renderTime` itself is raised after the routes of that frame have run, so it belongs to the
// next frame -- the one frame every entity-derived signal lags by (ADR-703).
//
// It reads the entity world's record of world events, never the director: that record is what a
// seek's replay rebuilds and checkpoints (`Composition::seekWithDirector` raises the beats as it
// steps; `EntityWorld::checkpoint` carries them), so the same question asked after a seek gets the
// answer a play got. The record keeps a minute and 128 events (`EntityWorld::kEventWindowSeconds`,
// `kEventCapacity`); a step's own beats are always the newest in it.
std::vector<signals::SignalId> Engine::stagingEventsBefore(double renderTime, double step) const {
    std::vector<signals::SignalId> out;
    const scene::Composition* comp = composition();
    if (stagingSignals_.empty() || comp == nullptr || !(step > 0.0)) {
        return out;
    }
    const entity::EntityWorld& world = comp->entityWorld();
    const double previous = renderTime - step;
    for (const entity::WorldEvent& e : world.worldEvents()) {
        if (e.time < previous - 1e-6 || e.time > renderTime - 1e-6) {
            continue;
        }
        const std::string_view name = world.eventName(e.type);
        for (const auto& [signal, id] : stagingSignals_) {
            if (signal == name && std::find(out.begin(), out.end(), id) == out.end()) {
                out.push_back(id);
            }
        }
    }
    return out;
}

// Fired on the frame after the beat was entered. A frame with no delta -- the frame a seek lands on,
// or a paused frame drawn again -- is the same instant as the step before it and carries what that
// step's frame carried: the window is the last step the engine took (the replay's 1/60 s grid after a
// seek, ADR-700), not nothing. Before this a seek that landed on the frame after a beam lit showed no
// beam event where the play showed one, so a route on it disagreed on exactly the landing frame.
// Carrying it again at dt = 0 moves no chain that has already consumed it: a one-pole and a ramp do not
// advance, a hold restarts at the same instant, and a delay line merges a second sample at the same
// instant into the first (`ProcessorChain::delay`).
void Engine::publishStagingSignals(const FrameTime& time) {
    if (time.deltaTime > 0.0) {
        stagingStep_ = time.deltaTime;
    }
    for (const signals::SignalId id : stagingEventsBefore(time.renderTime, stagingStep_)) {
        bus_.setEvent(id, true, 1.0f);
    }
    for (const auto& [id, strength] : contactEventsBefore(time.renderTime, stagingStep_)) {
        bus_.setEvent(id, true, strength);
    }
    publishContactFeeds(bus_, time.renderTime, stagingStep_);
}

// ADR-3238: a rule's `signal` is a bus event, declared before the routes that name it bind.
void Engine::declareContactSignals() {
    contactSignals_.clear();
    contactSignalsRevision_ = ~std::uint64_t{0};
    const scene::Composition* comp = composition();
    for (std::string& name : comp != nullptr ? comp->contactSignalNames() : std::vector<std::string>{}) {
        const signals::SignalId id = bus_.declare(name, 0.0f, 1.0f, true);
        bus_.setLabel(id, fmt::format("Contact: {}", std::string_view(name).substr(std::string_view("contact.").size())));
        contactSignals_.push_back({std::move(name), id});
    }
    // ADR-3256: a rule that begins or ceases to send what a feed names changes who drives that feed.
    for (std::size_t k = 0; k < contactFeeds_.size(); ++k) {
        if (contactFeedOf(k) != contactFeeds_[k]) {
            rebuildFeeds();
            restartLiveFeeds();
            break;
        }
    }
}

std::string Engine::contactFeedOf(std::size_t hit) const {
    const std::string& key = feeds_.hitSource(hit);
    const bool sent = audio::feedIsContact(key) &&
                      std::any_of(contactSignals_.begin(), contactSignals_.end(), [&](const ContactSignalId& s) { return s.name == key; });
    return sent ? key : std::string();
}

int Engine::feedElsewhere(std::size_t hit) const { return contactFeeds_[hit].empty() ? -1 : analysis::FeedRouting::kElsewhere; }

namespace {
// The lightest contact is half a hit and the hardest a whole one, as in what else answers one: a walking step touches at 0.08.
float hitOfContact(float strength) { return 0.5f + (0.5f * std::clamp(strength, 0.0f, 1.0f)); }
} // namespace

// ADR-3256: the response's hits, and what is left of them, from contacts. Both follow from the contact list and the second, as a
// played note's do, so a play and a jump agree; the model has no hits of its own there.
void Engine::publishContactFeeds(signals::SignalBus& bus, double renderTime, double step) {
    // A contact is heard a frame after it is made. Its envelope is counted from about then, so that a hit begins at its full height.
    constexpr double kHeardAfter = 1.0 / 30.0;
    for (std::size_t k = 0; k < contactFeeds_.size(); ++k) {
        scene::Composition* const comp = composition();
        if (contactFeeds_[k].empty() || comp == nullptr) {
            continue;
        }
        const auto hit = static_cast<sonic::ResponseHit>(k); // the feeds' hit classes come first, in the same order
        const sonic::ResponseSettings settings = sonic_ ? sonic_->response : sonic::ResponseSettings{};
        const double fall = sonic::hitRelease(hit, responseControls_, settings);
        float now = 0.0f;
        float left = 0.0f;
        if (step > 0.0) {
            const auto& sent = comp->contactSignals(renderTime, step);
            if (const auto list = sent.find(contactFeeds_[k]); list != sent.end()) {
                for (auto e = list->second.rbegin(); e != list->second.rend(); ++e) {
                    const double age = renderTime - e->at;
                    if (age > 8.0 * fall + kHeardAfter) {
                        break;
                    }
                    const float shaped = sonic::shapeHit(hitOfContact(e->strength), responseControls_);
                    left = std::max(left, shaped * static_cast<float>(std::exp(-std::max(0.0, age - kHeardAfter) / fall)));
                    if (e->at > renderTime - 2.0 * step + 1e-6) {
                        now = std::max(now, shaped);
                    }
                }
            }
        }
        bus.setEvent(contactFeedHits_[k], now > 0.0f, now);
        bus.set(contactFeedEnvs_[k], left);
    }
}

// As `stagingEventsBefore`: a frame carries what the frame before it touched, played or replayed.
std::vector<std::pair<signals::SignalId, float>> Engine::contactEventsBefore(double renderTime, double step) {
    std::vector<std::pair<signals::SignalId, float>> out;
    scene::Composition* comp = composition();
    if (contactSignals_.empty() || comp == nullptr || !(step > 0.0)) {
        return out;
    }
    const auto& sent = comp->contactSignals(renderTime, step);
    for (const ContactSignalId& signal : contactSignals_) {
        const auto it = sent.find(signal.name);
        if (it == sent.end()) {
            continue;
        }
        float strength = 0.0f;
        for (auto e = it->second.rbegin(); e != it->second.rend() && e->at > renderTime - 2.0 * step + 1e-6; ++e) {
            strength = std::max(strength, std::max(e->strength, 0.01f)); // a light touch is still one
        }
        if (strength > 0.0f) {
            out.emplace_back(signal.id, strength);
        }
    }
    return out;
}

comp::TextLayer& Engine::addTextLayer(std::string text, double startSeconds, double endSeconds) {
    comp::TextLayer& layer = layers_.addText(std::move(text), startSeconds, endSeconds);
    layer.attach(params_);
    rebind();
    return layer;
}

comp::ShapeLayer& Engine::addShapeLayer(comp::ShapeKind shape) {
    comp::ShapeLayer& layer = layers_.addShape(shape);
    layer.attach(params_);
    rebind();
    return layer;
}

Result<std::filesystem::path> Engine::pictureInProject(const std::filesystem::path& file) const {
    if (auto read = comp::loadPicture(file); !read) {
        return fail("'{}' cannot be used: {}", file.filename().string(), read.error().message);
    }
    if (projectPath_.empty()) {
        return file;
    }
    const std::filesystem::path folder = std::filesystem::absolute(projectPath_).parent_path();
    if (api::classifyReference(folder, file).scope != api::ReferenceScope::External) {
        return file;
    }
    const std::filesystem::path to = api::placeForCopy(folder / "assets" / "textures", file, {});
    std::error_code ec;
    if (!std::filesystem::exists(to, ec)) {
        std::filesystem::create_directories(to.parent_path(), ec);
        if (auto copied = api::copyFileAtomic(file, to); !copied) {
            return fail("'{}' cannot be copied into the project: {}", file.filename().string(), copied.error().message);
        }
    }
    return to;
}

Result<comp::PictureLayer*> Engine::addPictureLayer(const std::filesystem::path& file) {
    const auto here = pictureInProject(file);
    if (!here) {
        return std::unexpected(here.error());
    }
    auto made = std::make_unique<comp::PictureLayer>();
    made->name = file.stem().string();
    made->setFile(*here);
    made->load();
    auto& layer = static_cast<comp::PictureLayer&>(layers_.add(std::move(made)));
    layer.attach(params_);
    rebind();
    return &layer;
}

Result<void> Engine::setLayerPicture(std::uint32_t id, const std::filesystem::path& file) {
    auto* layer = dynamic_cast<comp::PictureLayer*>(layers_.find(id));
    if (layer == nullptr) {
        return fail("layer {} is not a picture", id);
    }
    const auto here = pictureInProject(file);
    if (!here) {
        return std::unexpected(here.error());
    }
    layer->setFile(*here);
    layer->load();
    return {};
}

bool Engine::removeLayer(std::uint32_t id) {
    const comp::Layer* layer = layers_.find(id);
    if (layer == nullptr) {
        return false;
    }
    timeline_.unbind();
    layers_.removeParameters(params_, *layer);
    // Tracks that were driving the layer that just left would sit unbound for ever. Dropping them
    // with the layer is the honest thing: the alternative is a saved project full of tracks aimed
    // at nothing, which is exactly the failure this system was built to stop having.
    auto& tracks = timeline_.tracks();
    const std::string prefix = fmt::format("layers/{}/", id);
    std::erase_if(tracks, [&](const params::Track& t) { return t.target.rfind(prefix, 0) == 0; });
    const bool removed = layers_.remove(id);
    rebind();
    return removed;
}

comp::Layer* Engine::duplicateLayer(std::uint32_t id) {
    comp::Layer* copy = layers_.duplicate(id);
    if (copy != nullptr) {
        copy->attach(params_);
        rebind();
    }
    return copy;
}

void Engine::resetCameraState() {
    focusState_.reset();
    cameraStateReset_ = true;
}

std::size_t Engine::addDefaultEffectRoutes(std::string_view effectId) {
    // The type decides the routes, so an effect that is not there has none to add.
    const std::size_t at = world::findEffect(effects_, effectId);
    if (at == effects_.size()) {
        return 0;
    }
    const std::string prefix = world::effectParameterPrefix(effectId);
    for (const params::ModRoute& r : modulator_.routes()) {
        if (r.target.starts_with(prefix)) {
            return 0; // already automated; leave whatever somebody set up alone
        }
    }
    // ADR-703: `owner.` sources resolved against the instance's owner. An owner that cannot give
    // one of them a meaning (a World-owned type whose route reads its owner's speed) refuses the
    // whole set by name rather than installing a route that binds to nothing.
    auto resolved = world::defaultEffectRoutes(effects_[at]);
    if (!resolved) {
        log::warn("{}", resolved.error().message);
        noteBindingProblem(resolved.error().message);
        return 0;
    }
    std::size_t added = 0;
    for (params::ModRoute& r : *resolved) {
        if (params_.find(r.target) == nullptr) {
            log::warn("default route for effect '{}' targets '{}', which is not a parameter; skipped",
                      effectId, r.target);
            continue;
        }
        modulator_.addRoute(std::move(r));
        ++added;
    }
    if (added > 0) {
        rebind(); // the routes hold pointers into the parameter set, and bind is what fills them
        log::debug("attached {} default audio route(s) to effect '{}'", added, effectId);
    }
    return added;
}

void Engine::addDefaultPostRoutes() {
    auto has = [&](const char* target) {
        for (const auto& r : modulator_.routes()) {
            if (r.target == target) {
                return true;
            }
        }
        return false;
    };
    if (!has("post/bloom/intensity")) {
        params::ModRoute r{.source = "audio.rms", .target = "post/bloom/intensity", .amount = 0.6f};
        r.chain.attackMs = 30.0f;
        r.chain.decayMs = 400.0f;
        modulator_.addRoute(r);
    }
    if (!has("post/lens/chromaticAberration")) {
        params::ModRoute r{.source = "audio.onset", .target = "post/lens/chromaticAberration", .amount = 0.35f};
        r.chain.envelope = params::EnvelopeMode::PeakHold;
        r.chain.envelopeHoldMs = 20.0f;
        r.chain.envelopeFallPerSecond = 6.0f;
        modulator_.addRoute(r);
    }
}

// ---- binding, effects and the parameter surface -----------------------------------------------

void Engine::rebind() {
    // ADR-703: before the bind, so an `entity.<name>.*` source a route names is a declared signal
    // by the time the modulator resolves it.
    refreshHistorySubscriptions();
    declareContactSignals();
    declareStagingSignals(); // ADR-930: likewise the staging beats, before the routes naming them bind
    if (auto* comp = composition()) {
        comp->publishFieldProbes(bus_); // ADR-1402: a resonance probe's signal, before a route naming it binds
    }
    if (controlSource().needsAttach()) {
        sources_.attach(bus_, params_); // new control channels must exist on the bus first
    }
    // ADR-902: the bind checks every route it resolves against the scene's facts -- unless a project
    // is half-loaded, when it checks against the bus and parameters alone and the load reports the
    // rest once the scene is whole (reportRouteLiveness).
    {
        scene::LivenessInputs inputs = livenessInputs();
        inputs.judgeSilence = false; // "no audio yet" is the load's question, not the bind's
        inputs.judgeLiveSignals = false;
        const scene::SceneLivenessFacts facts(inputs);
        modulator_.setLivenessFacts(livenessReady_ ? &facts : nullptr);
        const auto bound = modulator_.bind(bus_, params_);
        modulator_.setLivenessFacts(nullptr);
        if (!bound) {
            log::warn("modulation bind: {}", bound.error().message);
            noteBindingProblem(fmt::format("modulation: {}", bound.error().message));
        }
    }
    if (auto r = timeline_.bind(params_); !r) {
        log::warn("{}", r.error().message);
        noteBindingProblem(r.error().message);
    }
    // An entity whose reaction resolved to nothing is the same class of failure and belongs in the
    // same list: a binding that does nothing must be visible somewhere a person looks, not only in
    // a log line that scrolled past at start-up.
    if (const auto* comp = composition()) {
        for (const std::string& problem : comp->entityProblems()) {
            noteBindingProblem(problem);
        }
        // ADR-2020: a gltf node's water material that names nothing in its asset is the same kind of silence.
        for (std::string& problem : comp->waterMaterialProblems()) {
            noteBindingProblem(std::move(problem));
        }
    }
}

void Engine::noteBindingProblem(std::string message) {
    if (std::find(projectWarnings_.begin(), projectWarnings_.end(), message) != projectWarnings_.end()) {
        return;
    }
    projectWarnings_.push_back(std::move(message));
}

// ---- route and parameter liveness (ADR-902) ---------------------------------------------------

scene::LivenessInputs Engine::livenessInputs() const {
    scene::LivenessInputs in;
    in.bus = &bus_;
    in.params = &params_;
    in.sources = &sources_;
    in.composition = composition();
    in.effects = effects_;
    in.shots = effectShots(); // ADR-947
    in.track = track_.get();
    in.markers = sequence_.markers;
    in.history = &historyBank_;
    in.meter = meter();
    in.durationSeconds = durationSeconds();
    in.frameRate = render_.fps > 0.0 ? render_.fps : 60.0;
    // An analysed track, or a live input whose analysis runs as it plays: either moves audio.*. So does a project made
    // to be played live (`sonic.live`, ADR-1025) or any project in the live editor: its audio is the input that opens
    // after the load. Without this, loading Talking Heads live warned that 128 of its routes were dead.
    in.hasAudio = (track_ != nullptr && !track_->empty()) || input_ != nullptr || mode_ == EngineMode::Live ||
                  projectIsLive();
    in.hasTempo = in.hasAudio || tempoOverride_.available || embeddedTempo_.available;
    in.offline = mode_ == EngineMode::Offline;
    in.liveInputRunning = liveSonic_.running(); // ADR-3320
    in.projectLive = projectIsLive();
    in.hasSongCharacter = sonic_ != nullptr && track_ != nullptr && !track_->empty();
    in.contactHits = contactFeeds_;
    in.hasSongNotes = sonic_ != nullptr && !sonic_->notes.notes.empty();
    in.harmonyHearsKeys = harmonyHearsKeys(); // ADR-3397
    // ADR-916: the tear rule asks whether anything lifts a water's tear amount.
    in.modulator = &modulator_;
    in.timeline = &timeline_;
    return in;
}

scene::RouteAudit Engine::auditRoutes() const {
    return scene::auditProject(livenessInputs(), modulator_, timeline_);
}

void Engine::reportRouteLiveness() {
    const scene::RouteAudit audit = auditRoutes();
    std::size_t dead = 0;
    std::size_t hazard = 0;
    const auto report = [&](const char* what, const std::vector<scene::AuditEntry>& entries) {
        for (const scene::AuditEntry& entry : entries) {
            for (const params::liveness::Finding& f : entry.findings) {
                if (f.verdict == params::liveness::Verdict::Live) {
                    continue;
                }
                const bool isDead = f.verdict == params::liveness::Verdict::Dead;
                (isDead ? dead : hazard) += 1;
                // The same key the modulator's bind logs under, so a route logged there is not logged
                // again here.
                const std::string key =
                    std::string(what) == "route"
                        ? fmt::format("{}|{}|{}|{}", f.rule, entry.detail.value("source", std::string()),
                                      entry.detail.value("target", std::string()), entry.detail.value("component", -1))
                        : fmt::format("{}|{}|{}", what, f.rule, entry.label);
                if (modulator_.firstReport(key)) {
                    log::warn("{} {} ({}) is {}: {} [{}]", what, entry.index, entry.label,
                              params::liveness::verdictName(f.verdict), f.reason, f.rule);
                }
                // Into the warnings a person reads, the dead ones -- except what the binds already put
                // there (a route or track that did not resolve), what somebody chose (disabled), and
                // what is about this session rather than the project (no audio loaded yet).
                static constexpr std::array<std::string_view, 8> kReportedElsewhere{
                    "disabled",        "unknown-source",         "unknown-depth-source", "unknown-target",
                    "not-modulatable", "component-out-of-range", "silent-source",        "live-only-source"};
                if (isDead && std::find(kReportedElsewhere.begin(), kReportedElsewhere.end(), f.rule) ==
                                  kReportedElsewhere.end()) {
                    noteBindingProblem(fmt::format("{} {} ({}) does nothing: {} [{}]", what, entry.index,
                                                   entry.label, f.reason, f.rule));
                }
            }
        }
    };
    report("route", audit.routes);
    report("track", audit.tracks);
    report("effect", audit.effects);
    if (dead > 0 || hazard > 0) {
        log::info("route liveness: {} dead and {} hazardous finding(s) over {} route(s), {} track(s) and {} "
                  "effect(s) (avgen --audit-routes writes the whole report)",
                  dead, hazard, audit.routes.size(), audit.tracks.size(), audit.effects.size());
    }
}

// ADR-702. The one entry point that changes which effects exist.
Result<void> Engine::setEffects(std::vector<world::EffectInstance> effects) {
    // Stored in stack order whatever order the caller built it in, then validated before anything
    // is touched, so a refusal leaves the engine exactly as it was.
    world::normaliseEffectOrder(effects);
    if (auto ok = world::validateEffects(effects); !ok) {
        return ok;
    }
    // The composition owns the authored set (it is what a save writes); the engine owns the live
    // one. Writing both here is what stops the panel and the file drifting apart.
    if (auto* comp = composition()) {
        if (auto ok = comp->setEffects(effects); !ok) {
            return ok;
        }
    }
    // The parameter set changes shape -- effects appear and disappear -- so the timeline has to let
    // go of its pointers before the old paths are removed, and rebind afterwards.
    timeline_.unbind();
    world::unregisterEffectParameters(params_, effectParams_);
    effects_ = std::move(effects);
    installEffects();
    reportedDeadFields_.clear();
    rebind();
    return {};
}

void Engine::installEffects() {
    if (!effects_.empty()) {
        effectParams_ = world::registerEffectParameters(params_, effects_);
    }
    world::effectEvaluationOrder(effects_, effectOrder_);
    effectStatus_.assign(effects_.size(), world::EffectStatus::Dormant);
    effectStatusReason_.assign(effects_.size(), std::string());
}

std::vector<world::EffectInstance> Engine::capturedEffects() const {
    std::vector<world::EffectInstance> authored;
    if (const auto* comp = composition()) {
        authored = comp->effects();
    } else {
        authored = effects_;
    }
    world::captureEffectParameters(effectParams_, authored);
    return authored;
}

Result<void> Engine::editEffects(const std::function<Result<void>(std::vector<world::EffectInstance>&)>& edit) {
    std::vector<world::EffectInstance> next = capturedEffects();
    if (auto ok = edit(next); !ok) {
        return ok;
    }
    return setEffects(std::move(next));
}

std::string_view Engine::effectStatusReason(std::string_view id) const {
    const std::size_t at = world::findEffect(effects_, id);
    return at < effectStatusReason_.size() ? std::string_view(effectStatusReason_[at]) : std::string_view();
}

world::EffectStatus Engine::effectStatus(std::string_view id) const {
    const std::size_t at = world::findEffect(effects_, id);
    return at < effectStatus_.size() ? effectStatus_[at] : world::EffectStatus::Dormant;
}

bool Engine::effectOwnerExists(const world::EffectOwner& owner) const {
    switch (owner.kind) {
    case world::EffectTarget::World:
    case world::EffectTarget::Camera: return true;
    case world::EffectTarget::Entity: {
        const auto* comp = composition();
        if (comp == nullptr) {
            return false;
        }
        for (const world::HeroPoint& h : comp->heroes()) {
            if (h.name == owner.name) {
                return true;
            }
        }
        return comp->findNode(owner.name) != nullptr;
    }
    case world::EffectTarget::Light: {
        const auto* comp = composition();
        if (comp == nullptr) {
            return false;
        }
        // A light owner is named by the light's stable id (ADR-278), the same identity its
        // `lights/<id>/...` parameters use.
        for (const auto& light : comp->authoredLights()) {
            if (scene::Composition::authoredLightId(light) == owner.name) {
                return true;
            }
        }
        return false;
    }
    }
    return false;
}

Result<std::size_t> Engine::renameEffectOwner(const world::EffectOwner& from, const world::EffectOwner& to) {
    // The routes are edited on a copy and only kept if the effect edit is, so a refused rename
    // leaves both halves as they were.
    std::vector<params::ModRoute> routes = modulator_.routes();
    std::size_t moved = 0;
    auto ok = editEffects([&](std::vector<world::EffectInstance>& list) -> Result<void> {
        moved = world::renameEffectOwner(list, routes, from, to);
        return {};
    });
    if (!ok) {
        return std::unexpected(ok.error());
    }
    modulator_.routes() = std::move(routes);
    rebind(); // the copies' parameter pointers predate the re-registration; bind refills them
    return moved;
}

void Engine::detachSceneParameters() {
    // ADR-896: the meter's parameters are about to go with the rest of the set; hold their values so
    // the re-registration carries them over.
    meterSettings_ = meterSettings();
    bar1BeatParam_ = nullptr;
    phraseBarsParam_ = nullptr;
    sectionPhrasesParam_ = nullptr;
    // ADR-1043: the palette's parameters go with the set; installController re-registers them.
    palette_.positionParam = nullptr;
    palette_.saturationParam = nullptr;
    palette_.valueParam = nullptr;
    palette_.selectParam = nullptr; // ADR-1420
    palette_.transitionParam = nullptr;
    palette_.lockParam = nullptr;
    palette_.holdParam = nullptr;
    lookPickers_.detach(); // ADR-3392
    harmony_.forgetParameters(); // ADR-3397
    if (auto* comp = composition()) {
        comp->detach();
    }
    shaderLayers_.detach();
    layers_.detach();
    timeline_.unbind();
    // ADR-702. After `timeline_.unbind()`, because a track aimed at an `fx/...` path holds a pointer
    // into the parameter that is about to go.
    world::unregisterEffectParameters(params_, effectParams_);
}

params::Track* Engine::recordKey(const std::string& path, int component, params::KeyInterp interp,
                                 params::TimeBase base) {
    auto* track = timeline_.recordKey(params_, path, component, timelineClock_.at(base), interp, base);
    if (track == nullptr) {
        log::warn("timeline: cannot key unknown parameter '{}'", path);
    }
    return track;
}

// ---- sources, presets, states and world macros ------------------------------------------------

signals::Source& Engine::addSource(const std::string& kind, const std::string& baseName) {
    std::string name = baseName;
    for (int i = 2; sources_.find(kind, name) != nullptr; ++i) {
        name = baseName + std::to_string(i);
    }
    auto source = signals::SourceRack::create(kind, name);
    if (!source) {
        log::error("unknown source kind '{}'", kind);
        source = signals::SourceRack::create("lfo", name);
    }
    auto& ref = sources_.add(std::move(source));
    rebind();
    return ref;
}

void Engine::removeSource(const std::string& kind, const std::string& name) {
    if (sources_.remove(kind, name)) {
        rebind();
    }
}

params::Preset& Engine::storePreset(const std::string& name) {
    return presets_.add(params::capturePreset(params_, name));
}

bool Engine::recallPreset(const std::string& name) {
    const auto* preset = presets_.find(name);
    if (preset == nullptr) {
        return false;
    }
    params::applyPreset(params_, *preset);
    return true;
}

void Engine::morphPresets(const std::string& a, const std::string& b, float t) {
    const auto* pa = presets_.find(a);
    const auto* pb = presets_.find(b);
    if (pa == nullptr || pb == nullptr) {
        return;
    }
    params::applyPresetBlend(params_, *pa, *pb, t);
}

bool Engine::goToState(const std::string& name, bool instant) {
    return states_.go(name, params_, presets_, instant, &runWrites_);
}

void Engine::ensureMacroKnob(const std::string& knob, float defaultValue) {
    auto* source = sources_.find("macro", "macros");
    if (source == nullptr) {
        source = &sources_.add(std::make_unique<signals::MacroSource>("macros"));
    }
    auto* macros = dynamic_cast<signals::MacroSource*>(source);
    if (macros == nullptr) {
        return;
    }
    const auto& knobs = macros->knobs();
    if (std::find(knobs.begin(), knobs.end(), knob) == knobs.end()) {
        macros->addKnob(knob, defaultValue);
        sources_.attach(bus_, params_); // new knob parameter and signal
    }
}

void Engine::applyWorldMacros() {
    // A director's knobs are world macros; installing them keeps a loaded project's director live.
    for (WorldMacro& m : director_.macros()) {
        bool known = false;
        for (const WorldMacro& existing : worldMacros_) {
            known = known || existing.name == m.name;
        }
        if (!known) {
            worldMacros_.push_back(std::move(m));
        }
    }
    for (const WorldMacro& m : worldMacros_) {
        ensureMacroKnob(m.name, m.defaultValue);
        applyWorldMacro(m, modulator_);
    }
    rebind();
}

void Engine::setWorldMacro(WorldMacro macro) {
    bool replaced = false;
    for (WorldMacro& m : worldMacros_) {
        if (m.name == macro.name) {
            m = macro;
            replaced = true;
        }
    }
    if (!replaced) {
        worldMacros_.push_back(macro);
    }
    ensureMacroKnob(macro.name, macro.defaultValue);
    applyWorldMacro(macro, modulator_);
    rebind();
}

void Engine::setDirector(WorldDirector director) {
    clearDirector();
    director_ = std::move(director);
    for (WorldMacro& macro : director_.macros()) {
        setWorldMacro(std::move(macro));
    }
}

void Engine::clearDirector() {
    for (const DirectorMapping& mapping : director_.mappings) {
        removeWorldMacro(directorKnobName(mapping.knob));
    }
    director_ = WorldDirector{};
}

LookApplyResult Engine::applyLookByName(const std::string& name) {
    for (const LookPreset& look : looks_) {
        if (look.name == name) {
            return applyLook(params_, look);
        }
    }
    return LookApplyResult{};
}

bool Engine::removeWorldMacro(const std::string& name) {
    const auto it = std::remove_if(worldMacros_.begin(), worldMacros_.end(),
                                   [&](const WorldMacro& m) { return m.name == name; });
    if (it == worldMacros_.end()) {
        return false;
    }
    worldMacros_.erase(it, worldMacros_.end());
    removeWorldMacroRoutes(name, modulator_);
    // The knob itself is a parameter on the macro source: remove it so a replaced director does
    // not leave stale knobs behind.
    if (auto* source = sources_.find("macro", "macros")) {
        if (auto* macros = dynamic_cast<signals::MacroSource*>(source)) {
            macros->removeKnob(name, params_);
        }
    }
    rebind();
    return true;
}

Result<std::uint32_t> Engine::addShaderLayer(const std::filesystem::path& path, shaders::LayerStage stage) {
    auto id = shaderLayers_.add(path, stage);
    if (id) {
        rebind();
    }
    return id;
}

void Engine::removeShaderLayer(std::uint32_t id) {
    if (shaderLayers_.remove(id)) {
        rebind();
    }
}

// ---- scenes, compositions and the environment -------------------------------------------------

Result<void> Engine::loadScene(const std::filesystem::path& path) {
    // Import first so a failed load leaves the current scene, parameters and routes untouched.
    auto ctrl = scene::GltfScene::load(path);
    if (!ctrl) {
        return std::unexpected(ctrl.error());
    }
    const float masterGain = modulator_.masterGain;
    detachSceneParameters();
    params_.clear();
    modulator_.clearRoutes();
    modulator_.masterGain = masterGain;
    (*ctrl)->attach(params_, modulator_);
    installController(std::move(*ctrl));
    auto applied = reapplyEnvironment();
    resetProjectBasis(); // ADR-2132: a scene opened on its own is a new document; its values are the origins
    return applied;
}

void Engine::newComposition() {
    const float masterGain = modulator_.masterGain;
    detachSceneParameters();
    params_.clear();
    modulator_.clearRoutes();
    modulator_.masterGain = masterGain;
    auto comp = std::make_unique<scene::Composition>(registry_, "composition");
    comp->attach(params_, modulator_);
    compositionPath_.clear();
    sceneEdit_ = SceneDocumentEdit{}; // ADR-2170: a new document
    sceneFileAhead_ = false;
    installController(std::move(comp));
    if (auto r = reapplyEnvironment(); !r) {
        log::warn("environment: {}", r.error().message);
    }
    resetProjectBasis(); // ADR-2132
}

Result<void> Engine::loadComposition(const std::filesystem::path& rawPath) {
    return loadComposition(rawPath, nlohmann::json());
}

Result<void> Engine::loadComposition(const std::filesystem::path& rawPath, const nlohmann::json& nodeEdits) {
    const auto path = std::filesystem::absolute(rawPath).lexically_normal();
    const project_use::Hold reading(path.parent_path()); // before the first file is read
    registry_.setBaseDirectory(path.parent_path());
    // ADR-1392: the asset cache keeps what THIS scene loads and lets the last one's go once it is installed.
    registry_.beginUse();
    auto comp = scene::Composition::loadFile(path, registry_, nodeEdits);
    if (!comp) {
        static_cast<void>(registry_.releaseUnused()); // nothing was replaced; nothing that was in use is lost
        return std::unexpected(comp.error());
    }
    ++projectGeneration_; // ADR-1390: a scene opened on its own replaces the world as a project does
    offlineWorker_->retire(); // ADR-3356: looks at the old one stop
    compositionPath_ = path;
    sceneEdit_ = SceneDocumentEdit{}; // ADR-2170: the composition is what the file says
    sceneFileAhead_ = false;
    auto installed = installComposition(std::move(*comp));
    const std::size_t released = registry_.releaseUnused();
    if (released > 0) {
        log::info("assets: released {} cached asset(s) the new scene does not use", released);
    }
    // ADR-2132: a scene opened is a new document (installComposition is also the in-session rebuild, which must not
    // move the origins -- hence here and not there). Inside a project load, the load takes its own basis afterwards.
    resetProjectBasis();
    return installed;
}

Result<void> Engine::setCompositionJson(const nlohmann::json& document) {
    // The registry keeps whatever base directory the current composition was loaded against, so a
    // document restored from memory resolves its assets exactly as the one it replaces did.
    auto comp = scene::Composition::fromJson(document, registry_);
    if (!comp) {
        return std::unexpected(comp.error());
    }
    // ADR-890: the editor's viewpoint is the person's, not the document's (ADR-391), so a document
    // put back in its own place -- an assistant task rolled back or aborted, a snapshot restored --
    // must not take it away. Left behind, the new composition re-seeds it from the film's camera
    // on the next frame, and the canvas jumps to wherever the director had the film: the same
    // "the director moved my camera" report by another road. A project *load* goes through
    // `loadComposition` and does not carry it, because a viewpoint in one world means nothing in
    // another.
    if (!rereadUnderPlayhead_) { // read twice before a frame: the first had the state
        beforeReread_ = {.seconds = transport_.positionSeconds(), .routes = modulator_.routes(), .drawn = {}, .pressed = {}};
        if (const scene::Composition* was = composition(); was != nullptr) {
            for (const scene::SkinnedRig& rig : was->scene().rigs) {
                beforeReread_.drawn[rig.name] = {rig.palette, rig.pose, rig.paletteTime};
            }
            beforeReread_.pressed = was->scene().presses.now;
        }
    }
    std::optional<scene::CameraPose> keepViewpoint;
    if (const scene::Composition* was = composition(); was != nullptr && was->editorCameraSeeded()) {
        keepViewpoint = was->editorCamera();
    }
    const scene::ViewportView keepView =
        composition() != nullptr ? composition()->viewportView() : scene::ViewportView{};
    auto installed = installComposition(std::move(*comp));
    captureSceneOwnedOrigins(); // the document may name other settings than the one it replaces
    if (scene::Composition* now = composition(); now != nullptr) {
        now->setViewportView(keepView);
        if (keepViewpoint) {
            now->setEditorCamera(*keepViewpoint);
        }
    }
    return installed;
}

Result<void> Engine::rereadScene(const nlohmann::json& document) {
    std::vector<params::ModRoute> routes = modulator_.routes();
    const scene::SceneController* was = controller_.get();
    auto read = setCompositionJson(sceneFromHistory(document));
    if (controller_.get() != was) {
        for (params::ModRoute& route : routes) {
            route.targetParam = nullptr;
        }
        modulator_.routes() = std::move(routes);
    }
    return read;
}

Result<void> Engine::installComposition(std::unique_ptr<scene::Composition> composition) {
    auto comp = std::move(composition);
    crowdSeriesKey_ = 0; // ADR-2225: the new composition has none of the crowd's inputs yet
    crowdSeriesComp_ = nullptr;
    const float masterGain = modulator_.masterGain;
    detachSceneParameters();
    params_.clear();
    modulator_.clearRoutes();
    modulator_.masterGain = masterGain;
    comp->attach(params_, modulator_);
    // ADR-059: the composition's own `post` block, kept until the parameters it names exist again.
    // `params_.clear()` above destroyed the previous set, and installController below is what
    // re-registers the post parameters -- reading postParams_ before that point is a dangling
    // pointer, which is exactly the bug the first version of this had.
    const nlohmann::json postJson = comp->postJson();
    // A scene file may carry its own environment map.
    if (!comp->environmentMap().empty()) {
        environmentPath_ = registry_.resolve(comp->environmentMap());
    }
    // ADR-582: the director's aim-follow table is camera automation, not scene content -- it is
    // saved beside `timeline`, not in the scene document -- so it survives a composition being
    // replaced exactly as the camera tracks and the shot spans it belongs with do. Without this an
    // assistant rollback (`setCompositionJson`) silently emptied it, the next save wrote the loss,
    // and the cut came back with its keys and without the follow. A project load still replaces it
    // from the document afterwards, cleared when absent.
    std::vector<scene::AimFollow> keepFollow;
    bool keepContinuousTake = false; // ADR-892: camera automation too, kept with the table
    if (const scene::Composition* was = this->composition()) {
        keepFollow = was->aimFollow();
        keepContinuousTake = was->continuousTake();
    }
    comp->setAimFollow(std::move(keepFollow));
    comp->setContinuousTake(keepContinuousTake);
    const std::size_t scenes = params_.ordered().size();
    installController(std::move(comp));
    rebuildMark_ = RebuildMark{.project = {}, .registrations = params_.registrations()};
    for (std::size_t i = scenes; i < params_.ordered().size(); ++i) {
        if (const std::string& path = params_.ordered()[i]->path(); !path.starts_with("fx/")) { // the scene's effects
            rebuildMark_.project.insert(path);
        }
    }
    // Now the parameters exist. The project's own `parameters` block is applied at the end of the
    // project load and still overrides anything set here.
    if (auto r = scene::applyPostJson(postJson, postParams_); !r) {
        return r;
    }
    return reapplyEnvironment();
}

Result<void> Engine::saveComposition(const std::filesystem::path& path) {
    finishSave();
    return saveCompositionThrough(path, [&](const scene::Composition& comp) { return comp.saveFile(path); });
}

Result<void> Engine::saveCompositionThrough(const std::filesystem::path& path,
                                            const std::function<Result<void>(const scene::Composition&)>& write) {
    auto* comp = composition();
    if (comp == nullptr) {
        return fail("the current scene is not a composition (use New Composition or add a node first)");
    }
    const params::RunWrites::Authored run(runWrites_, params_); // ADR-3276: what the author set, wherever the playhead is
    // Rebase every asset path on the scene file's folder so the file can move with its assets:
    // absolute first (against the current base), then relative to the new base.
    for (auto& node : comp->nodes()) {
        if (!node->asset.empty()) {
            node->asset = registry_.resolve(node->asset);
        }
    }
    registry_.setBaseDirectory(path.parent_path());
    for (auto& node : comp->nodes()) {
        if (!node->asset.empty()) {
            const std::string id = registry_.assetId(node->asset);
            node->asset = id.empty() ? registry_.relativise(node->asset) : std::filesystem::path(id);
        }
    }
    comp->setEnvironmentMap(environmentPath_.empty() ? std::filesystem::path()
                                                     : registry_.relativise(registry_.resolve(environmentPath_)));
    // The light rig is an asset path in the same environment block and was the one thing here that
    // did not move with the file. Saving `glowmere-valley-2-multicam` to the Desktop wrote
    // `../lightrigs/glowmere-valley.rig.json` unchanged -- still relative to `examples/world` --
    // so it resolved to `~/lightrigs/...` and the scene opened without its lighting.
    const auto rigPath = comp->lightRigPath();
    if (!rigPath.empty()) {
        comp->rebaseLightRigPath(registry_.relativise(registry_.resolve(rigPath)));
    }
    if (auto r = write(*comp); !r) {
        return r;
    }
    if (!environmentPath_.empty()) {
        comp->setEnvironmentMap(environmentPath_);
    }
    if (!rigPath.empty()) {
        comp->rebaseLightRigPath(rigPath); // the live session keeps the path it was loaded with
    }
    compositionPath_ = path;
    sceneEdit_ = SceneDocumentEdit{}; // ADR-2170: the file now holds the document
    sceneFileAhead_ = false;
    sceneHoldsItsValues();
    return {};
}

void Engine::sceneHoldsItsValues() {
    // ADR-3276: the file now holds the values these parameters have, not the ones they opened with, so one set back to
    // its opening value must be written or the file's would answer for it. A null origin equals no value.
    const nlohmann::json written = [&] {
        const scene::Composition::AuthoredValues authored(*composition());
        return params::overrideParameters(params_, parameterBasis_);
    }();
    for (const auto& [parameter, value] : written.items()) {
        parameterBasis_.origins[parameter] = nullptr;
    }
}

Result<scene::CompositionNode*> Engine::addNode(scene::CompositionNode node) {
    if (composition() == nullptr) {
        newComposition();
    }
    auto added = composition()->addNode(std::move(node));
    if (added) {
        rebind();
    }
    return added;
}

void Engine::removeNode(const std::string& name) {
    if (auto* comp = composition()) {
        if (comp->removeNode(name)) {
            rebind();
        }
    }
}

void Engine::loadOrbScene() {
    detachSceneParameters();
    params_.clear();
    modulator_.clearRoutes();
    installController(std::make_unique<scene::OrbScene>(params_, modulator_));
    if (auto r = reapplyEnvironment(); !r) {
        log::warn("environment: {}", r.error().message);
    }
    resetProjectBasis(); // ADR-2132
}

Result<void> Engine::reapplyEnvironment() {
    if (environmentPath_.empty()) {
        return {};
    }
    if (auto* comp = composition()) {
        // A composition rebuilds its texture list, so it owns its environment map (loaded
        // through the registry on rebuild).
        comp->setEnvironmentMap(environmentPath_);
        return {};
    }
    auto image = assets::loadImage(environmentPath_, false);
    if (!image) {
        return std::unexpected(image.error());
    }
    if (!image->isHdr()) {
        return fail("'{}' is not an HDR image", environmentPath_.string());
    }
    auto& sc = controller_->scene();
    sc.environment.environmentMap = sc.addTexture(std::move(*image));
    return {};
}

Result<void> Engine::loadEnvironment(const std::filesystem::path& path) {
    auto image = assets::loadImage(path, false);
    if (!image) {
        return std::unexpected(image.error());
    }
    if (!image->isHdr()) {
        return fail("'{}' is not an HDR (Radiance .hdr) image", path.string());
    }
    if (auto* comp = composition()) {
        comp->setEnvironmentMap(path);
    } else {
        auto& sc = controller_->scene();
        sc.environment.environmentMap = sc.addTexture(std::move(*image));
    }
    environmentPath_ = path;
    log::info("environment map '{}' installed", path.filename().string());
    return {};
}

Result<void> Engine::loadFile(const std::filesystem::path& path) try {
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (ext == ".gltf" || ext == ".glb") {
        return loadScene(path);
    }
    if (ext == ".hdr") {
        return loadEnvironment(path);
    }
    if (ext == ".json") {
        // ADR-3068: read once for the open; loadProject takes this same document, and the slot is empty after.
        const auto doc = readJsonFile(path);
        const bool composition = doc && doc->is_object() &&
                                 doc->value("format", std::string()) == scene::Composition::kFormatName;
        if (composition) {
            forgetJsonFile();
            return loadComposition(path);
        }
        auto loaded = loadProject(path);
        forgetJsonFile();
        return loaded;
    }
    if (ext == ".wgsl" || ext == ".isf") {
        auto id = addShaderLayer(path, shaders::LayerStage::Background);
        if (!id) {
            return std::unexpected(id.error());
        }
        return {};
    }
    auto duration = loadAudio(path);
    if (!duration) {
        return std::unexpected(duration.error());
    }
    return {};
} catch (const nlohmann::json::exception& e) {
    // A key of the wrong type (`"format": 1`) makes `.value()`/`.get<T>()` throw; nothing above
    // this caught it, so a damaged file terminated the application instead of failing to open
    // (tests/integration/test_project_malformed.cpp).
    forgetJsonFile(); // ADR-3068
    return fail("'{}' is not a valid project or scene: {}", path.string(), e.what());
}

Engine::~Engine() {
    finishSave(); // a person's save is never dropped
    liveFeeds_.reset(); // ADR-1580: reads `channels_`
    channels_.reset(); // ADR-1521: reads the input's streams
    runner_.reset();
    player_.reset();
}

// ---- audio ------------------------------------------------------------------------------------

Result<void> Engine::installAudio(std::shared_ptr<const audio::AudioFile> file) {
    heldSong_.reset(); // whatever was set aside, this replaces it
    if (!file || file->frameCount() == 0) {
        // An empty arrangement is "no audio", which is an ordinary state -- not a device with
        // nothing in it. Opening one for a buffer of no samples would hold the sound card for a
        // project that has none.
        if (mode_ == EngineMode::Live && player_) {
            // A live input's runner is not the player's: a project with no audio must not deafen it (ADR-1025).
            if (!input_) {
                runner_.reset();
            }
            static_cast<void>(player_->setSource(nullptr));
        }
        track_.reset();
        trackKey_ = {};
        audioFile_.reset();
        audioPath_.clear();
        // The tempo the audio brought with it goes when the audio does. Left standing it would be a
        // tempo attributed to a file that is no longer loaded -- and, worse, one that would keep
        // outranking the analyzer for whatever was loaded next. The override is NOT cleared here:
        // that belongs to the project, not to the audio.
        embeddedTempo_ = {};
        clock_.analysisCursor = 0;
        clock_.hasFrame = false;
        ++audioRevision_;
        refreshStemMixDiagnostics(); // ADR-1520
        rebuildFeeds(); // ADR-1581: no track, no grid
        refreshTransport();
        return {};
    }
    analyzerConfig_.sampleRate = file->sampleRate();
    // With a live input open the song is analysed and set aside: the runner is the input's, and the player gets nothing.
    const bool aside = input_ != nullptr;

    if (mode_ == EngineMode::Live && !aside) {
        runner_.reset();
        if (auto r = player_->setSource(file); !r) {
            return std::unexpected(r.error());
        }
        runner_ = std::make_unique<analysis::AnalysisRunner>(analyzerConfig_, player_->analysisStream());
        startRunner();
    }
    // The whole-track analysis, in *both* modes.
    //
    // Live playback reads the runner's per-frame stream and never touches this, so it was only
    // built offline -- which meant `track()` was null in the windowed application and anything
    // needing the whole piece could not exist there. The camera director is exactly that: a musical
    // structure is a fold over a complete track, so "Direct to Music" could never enable no matter
    // how much audio was loaded. A loaded *file* is a finite, known signal and can be analyzed up
    // front whatever mode is playing it; a live input genuinely has no track and correctly gets
    // none.
    //
    // It costs one pass over the file at load -- about 130 ms for ninety seconds -- and both of the
    // places that read `track_` are already behind a mode or player check, so this is inert for
    // live rendering.
    // The beat grid, seeded but not skipped (ADR-394).
    //
    // An embedded BPM is a number, not a grid: it has no beat phase, no downbeat and no bar line
    // in it. Skipping this pass because a tag supplied a number would leave the BeatTracker, the
    // Auto-director, the sequencer and every beat-driven route with nothing to consume -- and no
    // test in the feature would notice. So the pass always runs.
    //
    // What the tag buys is not time -- the cost here is the onset/STFT pass, which every other
    // audio-reactive signal needs anyway and which no tag can replace. It buys *accuracy*: the
    // tempogram's log-Gaussian prior is centred on the known BPM and narrowed, which removes the
    // half/double-tempo octave error the default prior at 120 exists to mitigate and cannot always
    // resolve. The search still runs; it is simply told where to look.
    analysis::BeatTrackerConfig beatConfig;
    if (embeddedTempo_.available) {
        beatConfig.preferredBpm = static_cast<float>(embeddedTempo_.bpm);
        beatConfig.priorWidthOctaves = audio::kSeededPriorWidthOctaves;
        log::info("beat tracking seeded from embedded tempo: {:g} bpm (prior width {:g} octaves)",
                  embeddedTempo_.bpm, audio::kSeededPriorWidthOctaves);
    }
    // ADR-3071: from the on-disk analysis cache when this song, these parameters and this analyzer were analysed before.
    const auto analysisStarted = std::chrono::steady_clock::now();
    analysis::CachedTrack analysed =
        analysis::analyzeTrackCached(*file, analyzerConfig_, beatConfig, analysis::AnalysisCache::shared());
    track_ = std::make_shared<analysis::AnalysisTrack>(std::move(analysed.track));
    trackKey_ = analysed.key;
    clock_.analysisCursor = 0;
    log::info("analyzed {:.2f} s of audio: {} frames{} in {:.0f} ms", file->durationSeconds(), track_->frames().size(),
              analysed.hit ? " (from the analysis cache)" : "",
              std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - analysisStarted).count());
    audioFile_ = std::move(file);
    if (aside) {
        analyzerConfig_.sampleRate = input_->sampleRate();
        setSongAside();
        return {};
    }
    ++audioRevision_;
    refreshSonicTimbre(); // ADR-1020: only when the project has a `sonic` block
    refreshStemMixDiagnostics(); // ADR-1520: the stems' span and rate against the new mix
    rebuildFeeds(); // ADR-1580/1581: the grid and the response feed over the new track
    modulator_.resetState();
    clock_.music.reset();
    clock_.hasFrame = false;
    // The piece just got a length, or a different one. Refreshed here rather than left to the next
    // frame so that everything which asks the engine how long the project is between loading and
    // rendering -- the AI tools, a script, a render job built before the first tick -- gets the
    // answer the file just gave.
    refreshTransport();
    return {};
}

void Engine::setSongAside() {
    if (!audioFile_) {
        return; // nothing loaded, or already set aside
    }
    heldSong_ = HeldSong{std::move(audioFile_), std::move(track_), trackKey_, embeddedTempo_};
    audioFile_.reset();
    track_.reset();
    trackKey_ = {};
    embeddedTempo_ = {};
    audioFollowing_ = false;
    if (player_) {
        static_cast<void>(player_->setSource(nullptr)); // releasing a source cannot fail
    }
    clock_.analysisCursor = 0;
    ++audioRevision_;
    refreshStemMixDiagnostics();
    rebuildFeeds();
    refreshTransport();
}

void Engine::restoreSong() {
    if (!heldSong_) {
        return;
    }
    audioFile_ = std::move(heldSong_->file);
    track_ = std::move(heldSong_->track);
    trackKey_ = heldSong_->trackKey;
    embeddedTempo_ = heldSong_->embeddedTempo;
    heldSong_.reset();
    analyzerConfig_.sampleRate = audioFile_->sampleRate();
    if (player_) {
        if (auto r = player_->setSource(audioFile_); !r) {
            log::warn("audio: the song could not be given back to the output device: {}", r.error().message);
        } else {
            runner_ = std::make_unique<analysis::AnalysisRunner>(analyzerConfig_, player_->analysisStream());
            startRunner();
        }
    }
    clock_.analysisCursor = 0;
    ++audioRevision_;
    refreshSonicTimbre();
    refreshStemMixDiagnostics();
    rebuildFeeds();
    modulator_.resetState();
    clock_.music.reset();
    clock_.hasFrame = false;
    refreshTransport();
    if (auto r = syncAudioToTransport(true); !r) {
        log::warn("audio: {}", r.error().message);
    }
}

// ---- analysis stems (ADR-1520) ----------------------------------------------------------------

void Engine::setStems(std::vector<audio::StemSource> wanted) {
    // Keys: kept when valid and unique, otherwise made from the label -- and said, because routes follow keys.
    std::vector<std::string> taken;
    for (audio::StemSource& stem : wanted) {
        if (stem.label.empty()) {
            stem.label = stem.key.empty() ? stem.file.stem().string() : stem.key;
        }
        if (!audio::validStemKey(stem.key) || std::find(taken.begin(), taken.end(), stem.key) != taken.end()) {
            const std::string made = audio::makeStemKey(stem.label, taken);
            if (!stem.key.empty()) {
                noteBindingProblem(fmt::format("stem '{}': the key '{}' is not valid or is used twice; it is '{}' "
                                               "(routes on stem.{}.* follow the key)",
                                               stem.label, stem.key, made, made));
            }
            stem.key = made;
        }
        taken.push_back(stem.key);
    }
    // Reuse every analysis whose file and tier are unchanged; decode and analyse the rest, one thread per stem.
    std::vector<StemState> next(wanted.size());
    std::vector<std::size_t> todo;
    for (std::size_t i = 0; i < wanted.size(); ++i) {
        next[i].source = wanted[i];
        // ADR-1580: a stem a response feed names runs the hits tier, whatever its role.
        const bool tier = stemHitsTier(wanted[i]);
        const auto same = std::find_if(stems_.begin(), stems_.end(), [&](const StemState& old) {
            const bool oldTier = old.track ? old.track->hits() : stemHitsTier(old.source);
            return old.source.file == wanted[i].file && oldTier == tier && old.source.gainDb == wanted[i].gainDb;
        });
        if (same != stems_.end()) {
            next[i].report = same->report;
            next[i].track = same->track;
            next[i].probe = same->probe;
        } else {
            todo.push_back(i);
        }
    }
    {
        const auto started = std::chrono::steady_clock::now();
        std::vector<std::thread> workers;
        workers.reserve(todo.size());
        for (const std::size_t i : todo) {
            workers.emplace_back([&state = next[i], config = analyzerConfig_, tier = stemHitsTier(next[i].source)] {
                analysis::StemAnalysisConfig stemConfig;
                stemConfig.analyzer = config;
                stemConfig.hits = tier;
                stemConfig.gainDb = state.source.gainDb; // ADR-1582
                audio::StemFileFacts facts;
                // ADR-3071: from the on-disk analysis cache when this file's bytes and these parameters were analysed.
                auto track = analysis::analyzeStemFileCached(state.source.file, stemConfig, facts,
                                                             analysis::AnalysisCache::shared(), &state.fromCache);
                state.report = audio::checkStem(state.source, track ? &facts : nullptr,
                                                track ? std::string() : track.error().message);
                if (track && state.report.ok()) {
                    state.track = std::make_shared<const analysis::StemTrack>(std::move(*track));
                    state.probe = std::make_shared<const std::vector<float>>(std::move(facts.probe)); // ADR-1632
                }
            });
        }
        for (std::thread& w : workers) {
            w.join();
        }
        if (!todo.empty()) {
            const auto cached = static_cast<std::size_t>(
                std::count_if(todo.begin(), todo.end(), [&](std::size_t i) { return next[i].fromCache; }));
            log::info("stems: analysed {} of {} in {:.0f} ms ({} from the analysis cache)", todo.size(), next.size(),
                      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count(),
                      cached);
        }
    }
    // A key that left the list: its names stay declared (the bus cannot undeclare) and read inactive from now on. So
    // do the class names of a stem that is no longer a drums stem (ADR-1630); the rest republish on the next frame.
    for (const signals::StemSignals& old : stemSignals_) {
        old.publishInactive(bus_);
    }
    stems_ = std::move(next);
    stemSignals_.clear();
    for (const StemState& stem : stems_) {
        stemSignals_.push_back(
            signals::StemSignals::declare(bus_, stem.source.key, stem.source.label, stem.source.role));
        declareRole(stem.source.role); // ADR-1630
        for (const audio::StemDiagnostic& d : stem.report.diagnostics) {
            if (d.severity != audio::StemSeverity::Info) {
                noteBindingProblem(d.message);
            }
        }
    }
    refreshStemMixDiagnostics();
    publishRoles(bus_); // ADR-1630: a role whose sources all left reads inactive now, not at the next publish
    stemPreviousSeconds_ = -1.0;
    ++stemsRevision_;
    rebuildFeeds(); // ADR-1580/1581: a feed on a stem reads its new analysis
    rebind(); // a route on stem.<key>.* written before the stem existed resolves now
}

void Engine::refreshStemMixDiagnostics() {
    const audio::MixFacts mix{.sampleRate = audioFile_ ? audioFile_->sampleRate() : 0u,
                              .durationSeconds = audioFile_ ? audioFile_->durationSeconds() : 0.0};
    for (StemState& stem : stems_) {
        stem.mix = audio::mixDiagnostics(stem.source, stem.report, mix);
    }
    // ADR-1632: the stem-set check -- channels, the sum against the mix, and each stem's lag. It warns; it never
    // corrects an offset.
    stemSet_ = audio::StemSetCheck{};
    if (!stems_.empty() && audioFile_ && audioFile_->frameCount() > 0) {
        const auto started = std::chrono::steady_clock::now();
        const std::vector<float> mixProbe = audio::stemProbe(audioFile_->mono(), audioFile_->sampleRate());
        std::vector<audio::StemSetMember> members;
        members.reserve(stems_.size());
        for (const StemState& stem : stems_) {
            members.push_back({.source = &stem.source,
                               .report = &stem.report,
                               .probe = stem.probe ? std::span<const float>(*stem.probe) : std::span<const float>{}});
        }
        stemSet_ = audio::checkStemSet(members, {.sampleRate = audioFile_->sampleRate(),
                                                 .channels = audioFile_->channels(),
                                                 .probe = mixProbe});
        for (std::size_t i = 0; i < stems_.size() && i < stemSet_.perStem.size(); ++i) {
            stems_[i].mix.insert(stems_[i].mix.end(), stemSet_.perStem[i].begin(), stemSet_.perStem[i].end());
            for (const audio::StemDiagnostic& d : stemSet_.perStem[i]) {
                if (d.severity == audio::StemSeverity::Warning) {
                    log::warn("{}", d.message); // and a project warning, below
                }
            }
        }
        const double tookMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        for (const audio::StemDiagnostic& d : stemSet_.set) {
            if (d.severity == audio::StemSeverity::Warning) {
                log::warn("{}", d.message);
                for (StemState& stem : stems_) {
                    stem.mix.push_back(d); // ADR-3205: about the set, so each of its stems says it (noted once, below)
                }
            } else {
                log::info("{} ({:.0f} ms)", d.message, tookMs);
            }
        }
    }
    for (const StemState& stem : stems_) {
        for (const audio::StemDiagnostic& d : stem.mix) {
            if (d.severity != audio::StemSeverity::Info) {
                noteBindingProblem(d.message);
            } else {
                log::info("{}", d.message);
            }
        }
    }
}

void Engine::publishStems(signals::SignalBus& bus, double from, double to) const {
    for (std::size_t i = 0; i < stems_.size() && i < stemSignals_.size(); ++i) {
        stemSignals_[i].publishTrack(bus, stems_[i].track.get(), stems_[i].source.offsetSeconds, from, to);
    }
    publishRoles(bus);
}

// ---- roles (ADR-1630) -------------------------------------------------------------------------------------------

bool Engine::fedForResponse(const audio::Feeds& feeds, const std::string& key, audio::SourceRole role) {
    return feeds.feedsResponse(key) || feeds.feedsResponse(audio::roleFeedKey(role));
}

bool Engine::stemHitsTier(const audio::StemSource& stem) const {
    return fedForResponse(feeds_, stem.key, stem.role);
}

void Engine::declareRole(audio::SourceRole role) {
    auto& slot = roleSignals_[static_cast<std::size_t>(role)];
    if (!slot) {
        slot = signals::StemSignals::declareRole(bus_, role);
    }
}

void Engine::publishRoles(signals::SignalBus& bus) const {
    // The first ACTIVE source of each role: the live input sources first (while an input is open; the stems read
    // inactive then unless a live source of the same key publishes them), then the stems, each in list order.
    for (std::size_t r = 0; r < roleSignals_.size(); ++r) {
        const auto& alias = roleSignals_[r];
        if (!alias) {
            continue;
        }
        const signals::StemSignals* chosen = nullptr;
        const auto consider = [&](const std::vector<signals::StemSignals>& list) {
            for (const signals::StemSignals& s : list) {
                if (chosen == nullptr && s.role == alias->role && s.active != signals::kInvalidSignal &&
                    s.active < bus.size() && bus.value(s.active) > 0.5f) {
                    chosen = &s;
                }
            }
        };
        if (input_ != nullptr) {
            consider(inputSignals_);
        }
        consider(stemSignals_);
        if (chosen != nullptr) {
            alias->copyFrom(bus, *chosen);
        } else {
            alias->publishInactive(bus);
        }
    }
}

// ---- feeds (ADR-1580, ADR-1581) ---------------------------------------------------------------------------------

namespace {

// The beat count (beats landed) at every frame of `times`, beat `b` landing on the frame nearest it, strictly
// increasing -- `AnalysisTrack`'s stamping, for a grid that is not the mix's own.
std::vector<std::uint32_t> beatCountsAt(std::span<const double> times, std::span<const double> beats) {
    std::vector<std::uint32_t> counts(times.size(), 0);
    if (times.empty()) {
        return counts;
    }
    std::vector<std::size_t> at;
    at.reserve(beats.size());
    for (const double t : beats) {
        auto i = static_cast<std::size_t>(std::lower_bound(times.begin(), times.end(), t) - times.begin());
        if (i >= times.size()) {
            i = times.size() - 1;
        } else if (i > 0 && t - times[i - 1] <= times[i] - t) {
            --i;
        }
        if (!at.empty()) {
            i = std::max(i, std::min(at.back() + 1, times.size() - 1));
        }
        at.push_back(i);
    }
    std::size_t next = 0;
    for (std::size_t i = 0; i < times.size(); ++i) {
        while (next < at.size() && at[next] <= i) {
            ++next;
        }
        counts[i] = static_cast<std::uint32_t>(next);
    }
    return counts;
}

} // namespace

void Engine::setFeeds(audio::Feeds feeds) {
    if (feeds == feeds_) {
        return;
    }
    const audio::Feeds before = std::move(feeds_);
    feeds_ = std::move(feeds);
    // A stem a response feed names needs the hits tier (the causal detector); one no longer named goes back to its own.
    bool retier = false;
    for (const StemState& stem : stems_) {
        retier = retier || fedForResponse(before, stem.source.key, stem.source.role) !=
                               fedForResponse(feeds_, stem.source.key, stem.source.role);
    }
    if (retier) {
        std::vector<audio::StemSource> sources;
        for (const StemState& stem : stems_) {
            sources.push_back(stem.source);
        }
        setStems(std::move(sources)); // rebuilds the feeds
    } else {
        rebuildFeeds();
    }
    restartLiveFeeds();
}

void Engine::restartLiveFeeds() {
    if (input_ && channels_) {
        std::vector<std::string> keys;
        for (const signals::StemSignals& s : inputSignals_) {
            keys.push_back(s.key);
        }
        channels_->stop();
        rebuildChannelAnalysis(keys); // the live sources' tiers, beat tracker and feed queues
    }
}

Engine::FeedState Engine::feedState(const std::string& key) const {
    FeedState out;
    out.key = key;
    if (key.empty()) {
        out.resolved = out.active = true;
        return out;
    }
    if (audio::feedIsContact(key)) { // ADR-3256
        out.resolved = out.active = std::find(contactFeeds_.begin(), contactFeeds_.end(), key) != contactFeeds_.end();
        return out;
    }
    if (input_) {
        if (const int i = liveSourceIndex(key); i >= 0) {
            out.resolved = out.live = true;
            out.active = inputSourceActive(static_cast<std::size_t>(i));
            return out;
        }
    }
    if (const StemState* stem = feedStem(key)) {
        out.resolved = true;
        out.active = stem->track != nullptr;
    }
    return out;
}

const Engine::StemState* Engine::feedStem(const std::string& key) const {
    // ADR-1630: a role reference is the first stem of that role.
    const auto role = audio::feedRole(key);
    for (const StemState& stem : stems_) {
        if (role ? stem.source.role == *role : stem.source.key == key) {
            return &stem;
        }
    }
    return nullptr;
}

int Engine::liveSourceIndex(const std::string& key) const {
    if (key.empty()) {
        return -1;
    }
    const auto role = audio::feedRole(key);
    for (std::size_t i = 0; i < inputSources_.size(); ++i) {
        if (role ? inputSources_[i].role == *role : inputSources_[i].key == key) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

std::optional<MusicRuntime::BeatFields> Engine::gridBeatAt(std::size_t frameIndex) const {
    if (gridBeatCount_.empty() || frameIndex >= gridBeatCount_.size()) {
        return std::nullopt;
    }
    const std::uint32_t count = gridBeatCount_[frameIndex];
    return MusicRuntime::BeatFields{.beat = frameIndex > 0 ? count > gridBeatCount_[frameIndex - 1] : count > 0,
                                    .beatCount = count};
}

// ---- the stored song answers (ADR-3204) ----

Hash128 Engine::songHash() const {
    if (!audioFile_) {
        return {};
    }
    if (songHashFile_ != audioFile_.get() || songHashRevision_ != audioRevision_) {
        songHash_ = analysis::songContentHash(*audioFile_);
        songHashFile_ = audioFile_.get();
        songHashRevision_ = audioRevision_;
    }
    return songHash_;
}

const music::SongAnswers* Engine::songAnalysisForLoadedSong() const {
    // The hash is worked out only for a project that holds the block: opening one without it costs nothing.
    if (!songAnalysis_ || !audioFile_) {
        return nullptr;
    }
    return songAnalysis_->song == songHash().hex() ? &*songAnalysis_ : nullptr;
}

void Engine::setSongAnalysis(std::optional<music::SongAnswers> answers) {
    songAnalysis_ = std::move(answers);
    rebuildFeeds(); // the beat clock reads the block (or goes back to the analysed grid)
    refreshTransport();
}

void Engine::rebuildFeeds() {
    ++feedsRevision_;
    const auto stemOf = [&](const std::string& key) -> const StemState* { return feedStem(key); };
    const auto liveKey = [&](const std::string& key) { return liveSourceIndex(key) >= 0; };
    const auto unresolved = [&](const char* feed, const std::string& key) {
        // ADR-1580: a key that names nothing is a project bug; the part reads the mix so a typo does not black out a
        // show, and it is said. A live input source of that key (or role) resolves it while an input is open.
        if (!feedsQuiet_ && !liveKey(key)) {
            noteBindingProblem(fmt::format("feeds.{}: there is no stem or input source '{}'; it follows the mix", feed,
                                           audio::feedValue(key)));
        }
    };

    for (std::size_t k = 0; k < contactFeeds_.size(); ++k) { // ADR-3256
        const std::string was = std::exchange(contactFeeds_[k], contactFeedOf(k));
        const std::string hit = std::string("response.") + audio::kFeedHitNames[k];
        contactFeedHits_[k] = bus_.find(hit).value_or(signals::kInvalidSignal);
        contactFeedEnvs_[k] = bus_.find(hit + "Env").value_or(signals::kInvalidSignal);
        if (!was.empty() && contactFeeds_[k].empty()) {
            bus_.set(contactFeedEnvs_[k], 0.0f); // without a song nothing else would write it again
        }
        if (const std::string& key = feeds_.hitSource(k); !feedsQuiet_ && contactFeeds_[k].empty() && audio::feedIsContact(key)) {
            noteBindingProblem(fmt::format("feeds.{}: no contact rule of this scene sends the signal '{}'; it follows the mix",
                                           feeds_.hit[k] ? audio::kFeedHitNames[k] : "hits", key));
        }
    }

    // ---- the grid (ADR-1581) ----
    grid_ = analysis::TrackedGrid{};
    gridBeatCount_.clear();
    // The mix's analysis frames' times, once, for the three grids that count beats on them.
    const auto beatCountsOnMix = [&](const std::vector<double>& beatTimes) {
        std::vector<double> mixTimes;
        mixTimes.reserve(track_->frames().size());
        for (const analysis::AnalysisFrame& f : track_->frames()) {
            mixTimes.push_back(f.timeSeconds);
        }
        return beatCountsAt(mixTimes, beatTimes);
    };
    if (track_ && !track_->empty()) {
        grid_.beats = track_->beats();
        grid_.meter = track_->meterEstimate();
        // ADR-3204: the beats the project stored, when they are about this song; the beat feed's stem and the manual
        // clock below still come first. Nothing is analysed or asked here: the answers are in the project.
        if (const music::SongAnswers* stored = songAnalysisForLoadedSong(); stored != nullptr && stored->beats.value) {
            const auto& cfg = track_->config();
            const float binHz = static_cast<float>(cfg.sampleRate) / static_cast<float>(cfg.windowSize);
            music::StoredGrid g = music::gridFromStoredBeats(*stored->beats.value, track_->frames(), binHz);
            grid_.beats = std::move(g.beats);
            grid_.meter = g.meter;
            grid_.stored = stored->beats.value->from.source;
            grid_.beatsPerBar = g.beatsPerBar;
            gridBeatCount_ = beatCountsOnMix(grid_.beats.beatTimes);
        }
    }
    if (!feeds_.beat.empty()) {
        const StemState* stem = stemOf(feeds_.beat);
        if (stem == nullptr) {
            unresolved("beat", feeds_.beat);
        } else if (stem->track && !stem->track->frames().empty()) {
            const auto& frames = stem->track->frames();
            std::vector<double> times;
            std::vector<float> onsets;
            std::vector<float> low;
            times.reserve(frames.size());
            onsets.reserve(frames.size());
            low.reserve(frames.size());
            std::size_t picked = 0;
            for (const analysis::StemFrame& f : frames) {
                times.push_back(f.timeSeconds);
                onsets.push_back(f.beatOnsetStrength);
                low.push_back(f.beatLowStrength);
                picked += f.beatOnset ? 1 : 0;
            }
            analysis::BeatTrackerConfig beatConfig;
            if (embeddedTempo_.available) {
                beatConfig.preferredBpm = static_cast<float>(embeddedTempo_.bpm);
                beatConfig.priorWidthOctaves = audio::kSeededPriorWidthOctaves;
            }
            analysis::OfflineBeats beats =
                analysis::trackGrid(times, onsets, low, picked, stem->track->hopSeconds(), beatConfig);
            if (beats.beatTimes.empty()) {
                if (!feedsQuiet_) {
                    noteBindingProblem(fmt::format("feeds.beat: no beat was found in stem '{}'; the beat clock "
                                                   "follows the mix",
                                                   feeds_.beat));
                }
            } else {
                for (double& t : beats.beatTimes) {
                    t += stem->source.offsetSeconds; // onto the project clock
                }
                grid_.beats = std::move(beats);
                grid_.sourceKey = stem->source.key;
                grid_.meter = {};
                grid_.stored.clear(); // a stem's grid is not the stored one
                grid_.beatsPerBar = 0;
                gridBeatCount_.clear();
                if (track_ && !track_->empty()) {
                    const auto& cfg = track_->config();
                    const float binHz = static_cast<float>(cfg.sampleRate) / static_cast<float>(cfg.windowSize);
                    grid_.meter = analysis::estimateMeter(track_->frames(), grid_.beats.beatTimes, binHz);
                    gridBeatCount_ = beatCountsOnMix(grid_.beats.beatTimes);
                }
                log::info("feeds: the beat clock follows stem '{}': {:.2f} bpm, {} beats", feeds_.beat,
                          grid_.beats.tempoBpm, grid_.beats.beatTimes.size());
            }
        }
    }

    // ---- the manual beat clock (ADR-1783): over every analysed grid ----
    if (manualBeatClock()) {
        const double period = 60.0 / tempoOverride_.bpm;
        const double anchor = *beatAnchor_;
        const double first = anchor - std::floor(anchor / period) * period; // the first beat at or after 0
        const double end = std::max(audioDurationSeconds(), anchor) + period;
        analysis::OfflineBeats beats;
        beats.tempoBpm = static_cast<float>(tempoOverride_.bpm);
        beats.confidence = 1.0f;
        for (double t = first; t <= end; t += period) {
            beats.beatTimes.push_back(t);
        }
        grid_ = analysis::TrackedGrid{};
        grid_.beats = std::move(beats);
        grid_.manual = true;
        // The marked beat is beat 1 of a bar.
        const auto anchorIndex = static_cast<int>(std::llround((anchor - first) / period));
        grid_.meter.valid = true;
        grid_.meter.downbeat = anchorIndex % 4;
        grid_.meter.downbeatConfidence = 1.0f;
        gridBeatCount_.clear();
        if (track_ && !track_->empty()) {
            gridBeatCount_ = beatCountsOnMix(grid_.beats.beatTimes);
        }
    }

    // ---- the audio history (ADR-1631): built in updateAudioHistory; a key that names nothing is said here ----
    if (!feeds_.spectrumSource().empty() && stemOf(feeds_.spectrumSource()) == nullptr) {
        unresolved(feeds_.historySpectrum ? "historySpectrum" : "history", feeds_.spectrumSource());
    }
    if (!feeds_.onsetsSource().empty() && feeds_.onsetsSource() != feeds_.spectrumSource() &&
        stemOf(feeds_.onsetsSource()) == nullptr) {
        unresolved(feeds_.historyOnsets ? "historyOnsets" : "history", feeds_.onsetsSource());
    }

    // ---- the response feed (ADR-1580) ----
    if (!sonic_) {
        return;
    }
    const std::uint64_t oldKey = sonic_->feedKey;
    sonic_->feed.clear();
    sonic_->feedKey = 0;
    if (track_ && !track_->empty() && feeds_.anyResponse() && sonic_->timbre.size() == track_->frames().size()) {
        std::vector<const StemState*> sources;
        analysis::FeedRouting routing;
        const auto route = [&](const char* feed, const std::string& key) -> int {
            if (key.empty()) {
                return -1;
            }
            const StemState* stem = stemOf(key);
            if (stem == nullptr) {
                unresolved(feed, key);
                return -1;
            }
            const auto it = std::find(sources.begin(), sources.end(), stem);
            if (it != sources.end()) {
                return static_cast<int>(it - sources.begin());
            }
            sources.push_back(stem);
            return static_cast<int>(sources.size()) - 1;
        };
        for (std::size_t k = 0; k < routing.hit.size(); ++k) {
            const std::string& key = feeds_.hitSource(k);
            routing.hit[k] = audio::feedIsContact(key) ? feedElsewhere(k) : route(audio::kFeedHitNames[k], key);
        }
        routing.levels = route("levels", feeds_.levels);
        if (routing.any()) {
            const auto& frames = track_->frames();
            std::vector<analysis::FeedFolder> folders(sources.size());
            std::vector<std::size_t> cursors(sources.size(), 0);
            std::vector<analysis::ResponseFeed> now(sources.size());
            std::vector<analysis::TimedFeed> window;
            sonic_->feed.reserve(frames.size());
            for (std::size_t i = 0; i < frames.size(); ++i) {
                const double t = frames[i].timeSeconds;
                for (std::size_t s = 0; s < sources.size(); ++s) {
                    const StemState& stem = *sources[s];
                    window.clear();
                    if (stem.track) {
                        const auto& hops = stem.track->frames();
                        const double offset = stem.source.offsetSeconds;
                        while (cursors[s] < hops.size() && hops[cursors[s]].timeSeconds + offset <= t) {
                            window.push_back({hops[cursors[s]].timeSeconds + offset, hops[cursors[s]].feed});
                            ++cursors[s];
                        }
                    }
                    const bool inSpan = stem.track != nullptr && t >= stem.source.offsetSeconds &&
                                        t <= stem.source.offsetSeconds + stem.track->durationSeconds();
                    now[s] = folders[s].fold(window, t, inSpan);
                }
                sonic_->feed.push_back(analysis::mergeFeeds(
                    analysis::ResponseFeed::fromCausal(sonic_->timbre[i].causal), now, routing));
            }
            sonic_->feedKey = std::hash<std::string>{}(feeds_.toJson().dump()) ^ (stemsRevision_ * 0x9e3779b97f4a7c15ull);
            if (sonic_->feedKey == 0) {
                sonic_->feedKey = 1;
            }
        }
    }
    if (sonic_->feedKey != oldKey) {
        clock_.sonic.reset(); // the response's history was another feed's
    }
}

Result<double> Engine::loadAudio(const std::filesystem::path& path) {
    // One file is an arrangement of one clip, and goes through exactly the same mixer as ten. That
    // is only safe because a one-clip mix is bit-identical to the file (ADR-103, and the test that
    // says so); it is worth it because there is then one audio path rather than two that agree most
    // of the time.
    // ADR-2414: a file that does not decode leaves the arrangement as it was. The arrangement is project state
    // (`projectBlocks.audio` since ADR-2397), so a failed load that kept the clip would make the project name the
    // file, and a rollback would keep the copy it should delete.
    const std::vector<audio::AudioClip> previousClips = audioClips_;
    const auto restorePrevious = [&] {
        audioClips_ = previousClips;
        (void)rebuildAudio();
    };
    if (auto r = setAudioClips({audio::AudioClip{.file = path}}); !r) {
        restorePrevious();
        return std::unexpected(r.error());
    }
    const auto song = heldSong_ ? heldSong_->file : audioFile_;
    if (!song) {
        restorePrevious();
        return fail("'{}' decoded to no audio", path.filename().string());
    }
    audioPath_ = path;
    return song->durationSeconds();
}

Result<void> Engine::setAudioClips(std::vector<audio::AudioClip> clips) {
    ++audioGeneration_; // ADR-2164: the arrangement is replaced, so a kept unresolved audio reference no longer applies
    audioClips_ = std::move(clips);
    return rebuildAudio();
}

Result<void> Engine::rebuildAudio() {
    const std::vector<std::string> failures = clipSources_.sync(audioClips_);
    if (audioClips_.size() == 1 && !failures.empty()) {
        // One file, and it did not load. That is exactly the old `loadAudio` failure, so it is
        // *returned* rather than noted: the project loader turns it into one warning in its own
        // words, and noting it here as well would report the same missing file twice.
        return fail("{}", failures.front());
    }
    for (const std::string& problem : failures) {
        noteBindingProblem(problem);
        log::warn("{}", problem);
    }
    auto mixed = audio::mixArrangement(audioClips_, clipSources_, &audioMix_);
    if (!mixed) {
        return std::unexpected(mixed.error());
    }
    for (const std::string& warning : audioMix_.warnings) {
        noteBindingProblem(warning);
        log::warn("{}", warning);
    }
    if (audioMix_.clipsMixed > 1) {
        log::info("audio: {} clip(s) mixed to {:.2f} s at {} Hz, {} ch in {:.1f} ms",
                  audioMix_.clipsMixed, audioMix_.durationSeconds, audioMix_.sampleRate,
                  audioMix_.channels, audioMix_.millis);
    }
    // Embedded Tempo of the arrangement, captured before the mix is installed -- the mixdown has
    // no container to read, so this is the last point it exists (ADR-394). Set before
    // `installAudio` because the whole-track analysis it runs is seeded from it.
    embeddedTempo_ = audio::arrangementEmbeddedTempo(audioClips_, clipSources_);
    if (embeddedTempo_.available && tempoOverride_.available) {
        // Precedence, stated where it would otherwise be violated: importing a file with a BPM in
        // it must not silently replace a tempo the artist typed.
        log::info("embedded tempo {:g} noted; tempo override {:g} kept", embeddedTempo_.bpm,
                  tempoOverride_.bpm);
    }
    auto shared = std::make_shared<const audio::AudioFile>(std::move(*mixed));
    if (auto r = installAudio(shared); !r) {
        return r;
    }
    // The path a project writes as its audio asset, and the one the UI shows. Only meaningful when
    // the arrangement is a single untouched file; anything richer is written as a clip list instead.
    audioPath_.clear();
    if (audioClips_.size() == 1 && audioClips_.front().enabled && (audioFile_ || heldSong_)) {
        audioPath_ = audioClips_.front().file;
    }
    return {};
}

// ---- transport --------------------------------------------------------------------------------

Result<void> Engine::play() {
    refreshTransport();
    // Play from the end starts again, which the transport decides; the position it lands on is what
    // the audio device has to be told about, so the device is synchronised after the state change
    // rather than before it.
    if (!transport_.play()) {
        return {}; // already playing: not a failure, and not a reason to restart the device
    }
    return syncAudioToTransport(true);
}

void Engine::pause() {
    transport_.pause();
    audioFollowing_ = false;
    if (player_) {
        player_->pause();
    }
}

void Engine::togglePlay() {
    if (isPlaying()) {
        pause();
    } else if (auto r = play(); !r) {
        log::warn("play: {}", r.error().message);
    }
}

void Engine::stop() {
    // Stop parks at the start of the play range -- the loop start with a loop on, else zero -- which
    // is the conventional stop and is what this did before by way of AudioPlayer::stop (pause, then
    // seek to 0). The seek carries the rest: modulation, sources, the music classifier, the beat
    // clock, the entities and the event scheduler.
    transport_.stopInPlace();
    audioFollowing_ = false;
    if (player_) {
        player_->pause();
    }
    seekSeconds(transport_.playStartSeconds());
}

void Engine::setSeekFrameRate(double fps) {
    // ADR-2239. A rate the replay cannot step (zero, negative, NaN) leaves the grid alone: 60 Hz is a seek, a refusal
    // here would be a render that cannot start.
    if (!(fps > 0.0) || !std::isfinite(fps)) {
        return;
    }
    seekStep_ = 1.0 / fps;
    seekRate_ = fps;
}

bool Engine::particleDriversAreLight(std::string* why) {
    const auto no = [&](const char* reason) {
        if (why != nullptr) {
            *why = reason;
        }
        return false;
    };
    if (std::getenv("AVGEN_SPAWN_BASE_FULL") != nullptr) {
        return no("AVGEN_SPAWN_BASE_FULL=1 (the measurement arm)");
    }
    const scene::Composition* comp = composition();
    if (comp == nullptr) {
        return no("the scene is not a composition");
    }
    if (!comp->everyParticleIsANode()) {
        return no("a particle system that is not a top-level node's (a nested composition's)");
    }
    if (comp->visibilityReadsTheCamera()) {
        return no("a camera journey (node visibility reads the camera, which only a full update places)");
    }
    const bool fields = controller_ != nullptr && !controller_->scene().fields.fields.empty();
    for (const params::ModRoute& r : modulator_.routes()) {
        if (!r.enabled) {
            continue;
        }
        const std::string_view target = r.target;
        if (!(target.starts_with("particles/") || target.ends_with("/visible"))) {
            continue;
        }
        if (!routeReplaysOnSeek(r)) {
            return no("a route onto a particle system whose source is not a function of time (control, entity, random)");
        }
        if (fields) {
            return no("a route onto a particle system in a scene with spatial fields (a field scales a route's depth)");
        }
    }
    return true;
}

bool Engine::routeReplaysOnSeek(const params::ModRoute& r) {
    ReplaySignals probe(*this);
    probe.begin(isPlaying(), durationSeconds());
    return probe.replays(r);
}

void Engine::replayComposition(double seconds, ReplaySignals* signalReplay) {
    scene::Composition* composition = this->composition();
    if (composition == nullptr) {
        return;
    }
    // The director first (ADR-209), because it is the tier above: it drops every claim, releases
    // every body it was holding and puts back every parameter it wrote -- so the re-simulation
    // below starts from the scene the file describes rather than from a beam left lit and a cow
    // left invisible twenty metres in the air. A scenario that autostarts picks up again on the
    // next frame, which is what makes the seeked second a function of the second rather than of
    // how the playhead got there.
    //
    // ADR-671 (the owner's ruling, 2026-09-21): and then *replays* it with the entities, so a
    // scrub -- and a render that starts mid-film -- lands the craft, the animals it lifts and
    // every character that perceives them exactly where a play from zero puts them. The
    // reset is inside `seekWithDirector`; what ADR-209 called "picks up again on the next
    // frame" is now "is where it would have been".
    // ADR-245: and the camera director's view of what has happened, for the same reason. An
    // event span observed before the jump describes a run of a scenario that the seek has just
    // abolished; carrying it over would cut to an event camera for an event that is no longer
    // happening.
    composition->clearCameraEventState();
    refreshTileMotion(); // ADR-1998: the song's ground, which the replay's bodies stand on and are thrown by
    refreshCrowdMotion(); // ADR-2225: the crowd's inputs on its own grid, before it seeks
    // No camera position and no distance-detail flag: a seek that culled by distance was a
    // function of where the camera happened to be, and ADR-267 measured that at 50.263 m over
    // eight explorers at thirty seconds. What used to be saved by skipping distant bodies is
    // bounded here instead, in the unit the cost is actually paid in (ADR-273).
    {
        const probe2::Add probeDirector(probe2::frame().directorResetMs); // TEMPORARY: phase 2
        // ADR-700: from the nearest simulation checkpoint, exact at any second. The window
        // (`AVGEN_SEEK_MODE=window`) and the whole-history replay (`=full`) stay reachable as
        // A/B arms out of one binary.
        static const entity::SeekMode seekMode = entity::SeekBudget::modeFromEnvironment();
        // ADR-703: what the replay re-applies to HIST is part of what its checkpoints were
        // taken under, so an edited transform track drops them.
        if (historyAutomation_ != nullptr) {
            historyBank_.setAutomationKey(historyAutomation_->key());
        }
        // The cues' source points into this sequence and is for this replay only, however it ends.
        struct ReplayedCues {
            scene::Composition& composition;
            ~ReplayedCues() { composition.setClipCueSource({}); }
        } const replayedCues{*composition};
        composition->setClipCueSource(seq::replayedCues(sequence_, sequenceReport_.events.clips, *composition));
        const bool windowed = replayWindow_ > 0.0 && seconds > replayWindow_; // ADR-3352
        composition->navigatedCrowd().setReplayWindow(replayWindow_);
        composition->navigatedCrowd().setReplayControl(replayControl_);
        composition->seekWithDirector(seconds, params_,
                                      entity::SeekBudget{.maxSeconds = windowed ? replayWindow_ : 90.0,
                                                         .maxBodySteps = seekBodyStepBudget_,
                                                         .mode = windowed ? entity::SeekMode::Window : seekMode,
                                                         .rate = seekRate_,
                                                         .control = replayControl_},
                                      seekStep_, signalReplay); // ADR-2239: the play's grid
    }
    // Skinning has its own "a frame ago", and a seek makes that sentence false: the joints were
    // not anywhere a frame ago. Left alone, the first frame after every scrub carries joint
    // motion vectors for a jump nobody made and the character smears. Told here rather than
    // collapsed here, because the rigs have not been re-posed at this point -- see
    // `SkinnedRig::reseedPrevious`.
    for (scene::SkinnedRig& rig : composition->scene().rigs) {
        rig.reseedAfterDiscontinuity();
    }
}

// ADR-3242: the scene was read again under a standing playhead, so its characters stand where the scene starts them. Only
// they are replayed: the piece's own signals never stopped.
void Engine::replayRereadScene() {
    rereadUnderPlayhead_ = false;
    BeforeReread before = std::exchange(beforeReread_, {});
    carryRouteStates(std::move(before.routes));
    scene::Composition* comp = composition();
    const double seconds = before.seconds; // the last frame's: a live transport is already at this one's
    if (comp == nullptr || seconds <= 0.0) {
        return;
    }
    comp->ensureBuilt(); // the characters are bound to the nodes as built
    std::vector<params::ModRoute> routes = modulator_.routes(); // the replay runs their chains from its own start
    ReplaySignals* signalReplay = nullptr;
    if (seekReplaysSignals()) {
        if (!replaySignals_) {
            replaySignals_ = std::make_unique<ReplaySignals>(*this);
        }
        replaySignals_->begin(isPlaying(), durationSeconds());
        signalReplay = replaySignals_.get();
    }
    replayComposition(seconds, signalReplay);
    modulator_.routes() = std::move(routes);
    // The next frame's motion is from where the last one drew them, and a character posed at a rate holds that pose until its
    // next beat. Standing still, one is posed again at once, as the edit may be of its pose. So with the plants: how they
    // leaned is where their motion is from.
    comp->scene().presses.now = std::move(before.pressed);
    for (scene::SkinnedRig& rig : comp->scene().rigs) {
        const auto drawn = before.drawn.find(rig.name);
        if (drawn != before.drawn.end() && !rig.palette.empty() && drawn->second.palette.size() == rig.palette.size() &&
            drawn->second.pose.local.size() == rig.skeleton.joints.size() && drawn->second.pose.weights.size() == rig.pose.weights.size()) {
            rig.palette = std::move(drawn->second.palette);
            rig.pose = std::move(drawn->second.pose);
            rig.paletteTime = isPlaying() ? drawn->second.at : -1.0;
            rig.posedByReplay = false;
            rig.reseedPrevious = false;
        } else if (rig.posedByReplay) {
            rig.reseedPrevious = false;
        }
    }
}

// ADR-3249: a route that is the same after the scene was read again goes on from where it was: its smoothing, its envelope,
// its level. One that is new or was changed starts empty.
void Engine::carryRouteStates(std::vector<params::ModRoute> before) {
    std::vector<bool> taken(before.size(), false);
    for (params::ModRoute& now : modulator_.routes()) {
        for (std::size_t i = 0; i < before.size(); ++i) {
            const params::ModRoute& was = before[i];
            if (!taken[i] && was.source == now.source && was.target == now.target && was.component == now.component &&
                params::routeToJson(was).at("chain") == params::routeToJson(now).at("chain")) {
                now.state = was.state;
                now.lastOutput = was.lastOutput;
                taken[i] = true;
                break;
            }
        }
    }
}

void Engine::seekSeconds(double seconds) {
    // ADR-182's control, and it is here rather than in the instrument on purpose: this is inside the
    // work a seek performs, so a calibration run slows the *pipeline* by a known amount and the
    // latency harness either sees it or is not a latency harness. Zero unless --latency-inject asked.
    if (!offMainThread_) {
        core::applyInjectedDelayForOpenInteraction();
    }
    // TEMPORARY (ui-responsiveness phase 2): every seek, wherever it came from.
    ++probe2::frame().seeks;
    const probe2::Add probeSeek(probe2::frame().seekMs);
    // Clamped by the transport first, and everything below resynchronises to the position it
    // actually took. Passing the *requested* second on to the entity world and the event scheduler
    // while the playhead sat somewhere else is how a seek past the end used to leave the two
    // disagreeing about where the piece was.
    const double target = transport_.seek(seconds);
    // ADR-3208: a host that runs no frames reads and steps from the instant it holds. Offline that instant is the
    // playhead (the transport follows renderTime), so left behind it put the playhead back where it had been on the
    // next read or step. Live, the world clock is its own; what the frame publishes is still out of date.
    if (mode_ == EngineMode::Offline) {
        lastRenderTime_ = target;
    }
    settledOnce_ = false;
    if (player_) {
        player_->seekSeconds(target);
    }
    // ADR-870: offline, with an analysed track, the signal pipeline is replayed to the target with
    // the entities and the live one continues from the replay's state -- the state a play from zero
    // has there. Otherwise (live, or no audio) it is reset, as it always was.
    const bool replaySignals = seekReplaysSignals();
    if (track_ && !replaySignals) {
        // The offline analysis cursor walks forward through the frames, so a backwards seek has to
        // rewind it or every frame between here and where it had got to is skipped. Rewound rather
        // than reset to zero: a forward seek keeps its place.
        clock_.analysisCursor = 0;
    }
    seconds = target;
    modulator_.resetState();
    sources_.reset();
    stemPreviousSeconds_ = -1.0; // ADR-1520: a jump is not an event
    if (!replaySignals) {
        // A seek discontinuity in the energy history reads as a drop; the detector must not carry
        // the old piece across it.
        clock_.music.reset();
        clock_.beatPhase = 0.0;
        clock_.lastAnalysisBeatCount = 0;
        // Nor is a jump a beat, a phrase boundary or a section change (ADR-896/899): the first frame
        // after it has no previous frame to have crossed anything since.
        clock_.haveClockBeats = false;
        clock_.lastPhraseIndex = SignalClock::kNoIndex;
        clock_.lastSectionIndex = SignalClock::kNoIndex;
        clock_.liveOverlaySeconds = -1.0;
    }
    ReplaySignals* signalReplay = nullptr;
    if (replaySignals) {
        if (!replaySignals_) {
            replaySignals_ = std::make_unique<ReplaySignals>(*this);
        }
        replaySignals_->begin(isPlaying(), durationSeconds());
        signalReplay = replaySignals_.get();
    }
    cueState_ = {};   // cues re-sync from the new position on the next frame
    cueApplied_ = false;
    // ADR-930: the frame a seek lands on carries the staging beats of the replay's last step, which is
    // on the replay's grid (ADR-700; ADR-2239: the seek's frame rate), whatever step the frames before the jump took.
    stagingStep_ = seekStep_;
    // ADR-398. `PostSettings::exposureReset` has documented itself as "(scene change, timeline
    // seek)" since it was written, and until this line only the scene change ever set it:
    // `resetCameraState` had exactly one caller, the composition install. So a scrub reset the
    // renderer's temporal history and left the METER on its pre-seek reading, and the first frames
    // after a jump from a night interior to a noon exterior were exposed for the interior and
    // walked out of it over the meter's adaptation time. The focus tracker behind the same call is
    // the same story one lens along.
    //
    // A seek is `TimelineStep::Jump` (core/pre_roll.hpp) and this is what a jump costs: the state
    // that was a function of the frames you came from is not a function of the frame you arrived
    // at. Re-rendering the same frame is NOT this case and must not take it -- a repeat has to
    // reproduce, which is why this sits in `seekSeconds` and not in the per-frame update.
    resetCameraState();
    // Entities, too (ADR-093). Until this existed a seek left every character exactly where the
    // playhead had walked it to, so scrubbing back to the same second twice gave two different
    // frames -- `EntityWorld::reset` was written for this and nothing ever called it. `seek` is
    // the version that belongs here: `reset` alone would put every character back at its t = 0
    // pose, which is a different frame from the one the seeked second actually has.
    rereadUnderPlayhead_ = false; // this is that replay
    replayComposition(seconds, signalReplay);
    // ADR-870: the live pipeline continues from where a play from zero stands after its frame at
    // the target -- the replay's state when that replay was exact, the pipeline run alone when it
    // was not (no composition, or the window). The bus's continuous values come with it; its
    // events do not, since a play clears them at the end of every frame.
    if (signalReplay != nullptr) {
        if (!signalReplay->exactAt(seconds)) {
            signalReplay->runTo(seconds);
        }
        clock_ = signalReplay->state();
        const signals::SignalBus& replayed = signalReplay->bus();
        for (std::size_t i = 0; i < replayed.size() && i < bus_.size(); ++i) {
            const auto id = static_cast<signals::SignalId>(i);
            if (replayed.info(id).isEvent) {
                bus_.setEvent(id, false);
            } else {
                bus_.set(id, replayed.value(id));
            }
        }
        stats_.analysisFrames = clock_.analysisCursor;
    } else if (mode_ == EngineMode::Offline) {
        // ADR-901: offline with no analysed track there is no signal replay to ride (ADR-870's
        // scope), but a route on a pure-in-time source -- an LFO, a scored timeline -- is still a
        // function of time: replay the routes on the pipeline alone, from zero, and leave the live
        // pipeline reset as it always was. Live mode is not replayed: its signals are not.
        if (!replaySignals_) {
            replaySignals_ = std::make_unique<ReplaySignals>(*this);
        }
        replaySignals_->begin(isPlaying(), durationSeconds());
        if (replaySignals_->replaysRoutes()) {
            replaySignals_->runTo(seconds);
        }
    }
    // ADR-1168: a project with scene states replays its control layer -- the sources, the state machine and every
    // route -- from zero to the target, on the play's own frame grid, so the seek lands where a play does.
    static const bool noControlReplay = std::getenv("AVGEN_NO_CONTROL_REPLAY") != nullptr; // A/B arm (bench)
    if (seekReplaysSignals() && controlReplayNeeded() && !noControlReplay) {
        replayControl(seconds);
    }
    // ADR-1420: the palette selector carries state (the blend, the hold, the advance's last level). Offline with an
    // analysed track and an advance signal the replay rebuilds, its steps from zero are replayed on the play's frame
    // grid, so a render started mid-track lands on the palette and blend a play from zero shows. Otherwise it
    // restarts at the selected state on the landing frame.
    lookPickers_.seeked(); // ADR-3392
    if (palette_.selector.enabled) {
        palette_.resetSelector();
        // ADR-3392: a palette that a look picker selects is a function of the song too, whatever advances it.
        const bool pickedPalette = lookPickers_.writes("palette/") && lookFrame(seconds, 0.0, false).song;
        ReplaySignals probe(*this);
        // ADR-1421: a change trigger's signals must be rebuilt by the replay too
        const auto& changeSignals = palette_.changeSignals();
        const bool replayable = (pickedPalette || (seekReplaysSignals() && !palette_.advanceSignal().empty())) &&
                                (palette_.advanceSignal().empty() || probe.bus().find(palette_.advanceSignal()).has_value()) &&
                                std::all_of(changeSignals.begin(), changeSignals.end(), [&](const std::string& n) {
                                    return probe.bus().find(n).has_value();
                                });
        if (replayable) {
            const double fps = renderSettings().fps > 0.0 ? renderSettings().fps : 60.0;
            probe.begin(isPlaying(), durationSeconds());
            probe.withoutRoutes();
            probe.reset();
            const auto frames = static_cast<std::uint64_t>(std::floor(std::max(seconds, 0.0) * fps + 1e-6));
            const std::uint64_t first = firstReplayed(frames, fps);
            core::replayBegins(replayControl_, frames + 1 - first);
            for (std::uint64_t k = first; k <= frames && core::replayProceeds(replayControl_); ++k) {
                const double now = static_cast<double>(k) / fps;
                if (!palette_.advanceSignal().empty() || !changeSignals.empty()) {
                    probe.build(now, k == 0 ? 0.0 : 1.0 / fps);
                }
                if (pickedPalette) {
                    for (params::IParameter* p : {palette_.selectParam, palette_.transitionParam, palette_.lockParam, palette_.holdParam}) {
                        if (p != nullptr) {
                            p->resetFinal();
                        }
                    }
                    lookPickers_.showSongAt(lookFrame(now, 0.0, false));
                    lookPickers_.apply(params_, shaderLayers_, "palette/");
                }
                palette_.step(now, probe.bus(), !pickedPalette);
            }
        }
    }
    replayHarmony(seconds); // ADR-3397
    // ADR-912: nothing to scan for a keyed cut across a jump; the renderer drops its history for the
    // jump itself.
    cutScanFrom_ = std::numeric_limits<double>::quiet_NaN();
    // A live event belongs to the moment it happened and the moment is gone; the scheduled tier is
    // rebased rather than cleared, so the next frame restores the standing intents at the new
    // playhead instead of replaying everything between here and there (ADR-098).
    sequenceEvents_.reset(seconds);
    firedEvents_.clear();
    // The timeline clock, now rather than on the next update. Everything above has just been told
    // the new second; leaving the clock a frame behind means anything that reads it between a seek
    // and the next frame -- a panel drawing the playhead, a script asserting where it landed, a tool
    // reporting the position -- sees the second the playhead has left.
    timelineClock_.seconds = seconds;
    // Any seek by any route settles the interactive request too. Without this a `stop()` or a
    // frame step would leave `seekEvaluatedSeconds_` naming a second the world is no longer at, and
    // the next drag's first frame would compare against a lie.
    seekRequestSeconds_ = seconds;
    seekEvaluatedSeconds_ = seconds;
    seekPending_ = false;
    // T3 for the interaction log: the authoritative state has changed. Everything above this line
    // is what a scrub costs, and the log's `input->ack` minus this is where it went.
    if (!offMainThread_) {
        core::interactions().markModel();
    }
}

// ADR-1168: the control layer, replayed. What a play from zero does to the sources, the scene states and the routes
// in every frame before `target`, on the play's grid (the render rate: frame k at k / fps, the first with dt 0), with
// the bus each of those frames saw rebuilt by a fresh signal replay. Scenes, entities and the timeline are not part
// of it -- the seek above has placed them -- so this is the control state only: the state machine's state, its
// transition and timers, every route's chain (integrals, followers, envelopes) and every source's own history (an
// interpret mapping's follower). A target off the grid lands on the frame before it.
bool Engine::controlReplayNeeded() const {
    if (!states_.states.empty()) {
        return true;
    }
    for (const auto& source : sources_.sources()) {
        // ADR-1602: a conditioned signal holds a route's chain state of its own, which only this replay rebuilds
        if (source->kind() == "signal") {
            return true;
        }
        // ADR-1801: so do the sources that count their triggers -- the k-th value of a sample-and-hold, an envelope's
        // stage -- which the signal replay does not rebuild (they are not pure in time)
        if (source->kind() == "random" || source->kind() == "envelope") {
            return true;
        }
    }
    for (const params::ModRoute& r : modulator_.routes()) {
        if (!r.enabled) {
            continue;
        }
        // ADR-1573: a route that feeds a source -- the macro knobs and source settings are parameters the sources read
        if (r.target.starts_with("macros/") || r.target.starts_with("sources/")) {
            return true;
        }
        // ADR-1801: an integrating route's running total remembers the whole film. The signal replay (ADR-901) steps
        // on its own 60 Hz grid, and a chain integrates per step: a play at the render's 30 fps reaches a different
        // total, and a route on a signal that replay does not rebuild restarts at 0. This replay steps on the play's
        // own grid, so the seek lands where the play does.
        if (r.chain.integrate) {
            return true;
        }
    }
    return false;
}

// ---- ADR-1998: the moving ground's music over the song ---------------------------------------------------------------
//
// The ground's routed parameters as a function of song time. A play draws the routes' finals frame by frame, and their
// chains are history; a seek's entity replay never wrote them, so what a body felt on a scrub was not what it felt on a
// play, and the bodies were kept on the parameters' bases (ADR-1964) -- the crests that threw them (ADR-1997) were the
// waves' authored rhythm, not the music. Offline every input of those routes is a function of time (ADR-901's
// replay), so the routes are run once over the song on a fixed grid and every surface reads that record at the instant
// it asks about: the drawn ground, the stance, the plan, the throw. Live there is no seek and the composition reads
// the live ground.
// ADR-1998, generalised for ADR-2225's crowd: the routes onto `inputs` run once over the song on a 60 Hz grid. One record
// for every surface that reads routes as a function of song time (the moving ground, the navigated crowd): its key is the
// song's signals plus every route onto the union of their parameters, so a second surface asking for the same set finds it
// cached. Null when nothing moves them (no route and no track).
const Engine::RouteRecord* Engine::ensureRouteRecord(const std::vector<params::IParameter*>& inputs, double duration) {
    scene::Composition* comp = composition();
    if (comp == nullptr || inputs.empty() || !(duration > 0.0)) {
        return nullptr;
    }
    const auto isInput = [&inputs](const params::IParameter* q) {
        return q != nullptr && std::find(inputs.begin(), inputs.end(), q) != inputs.end();
    };
    std::uint64_t h = 0x7111e5c0ffee1998ull;
    const auto mix = [&h](std::uint64_t v) { h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2); };
    const auto bits = [](float f) { return static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(f)); };
    // ---- what the record is a function of: the song's signals, and every route onto the ground with its sources
    mix(replaySignalKey(true));
    mix(std::bit_cast<std::uint64_t>(duration));
    mix(bits(modulator_.masterGain));
    bool anyRoute = false;
    const std::vector<params::ModRoute>& routes = modulator_.routes();
    for (std::size_t i = 0; i < routes.size(); ++i) {
        const params::ModRoute& r = routes[i];
        if (!r.enabled || !isInput(r.targetParam)) {
            continue;
        }
        anyRoute = true;
        mix(i);
        mix(std::hash<std::string>{}(r.source));
        mix(std::hash<std::string>{}(r.target));
        mix(std::hash<std::string>{}(r.depthSource));
        mix(static_cast<std::uint64_t>(r.component + 1));
        mix(static_cast<std::uint64_t>(r.op) | (static_cast<std::uint64_t>(r.polarity) << 8u) |
            (r.fromEntity ? 1ull << 16u : 0u) | (r.depthMissing ? 1ull << 17u : 0u));
        const params::ProcessorChain& c = r.chain;
        for (const float f : {r.amount, r.spatialGain, r.depthMin, r.depthMax, r.depthDefault.value_or(-1.0f), c.delayMs,
                              c.gain, c.offset, c.curveAmount, c.clampMin, c.clampMax, c.thresholdLevel, c.attackMs,
                              c.decayMs, c.envelopeHoldMs, c.envelopeFallPerSecond, c.remapInMin, c.remapInMax,
                              c.remapOutMin, c.remapOutMax, c.envelopeRefractoryMs, c.envelopeRearm, c.trendSeconds,
                              c.trendFastMs, c.trendFloor, c.springHz, c.springDamping, c.integrateMin, c.integrateMax,
                              c.normalizeSeconds, c.normalizeFloor, c.normalizeSmoothMs}) {
            mix(bits(f));
        }
        mix(static_cast<std::uint64_t>(c.curve) | (static_cast<std::uint64_t>(c.threshold) << 8u) |
            (static_cast<std::uint64_t>(c.envelope) << 16u) | (c.clampEnabled ? 1ull << 24u : 0u) |
            (c.remapEnabled ? 1ull << 25u : 0u) | (c.integrate ? 1ull << 26u : 0u));
    }
    bool anyTrack = false;
    for (const params::Track& tr : timeline_.tracks()) {
        anyTrack = anyTrack || (timeline_.enabled && tr.enabled && isInput(tr.param));
    }
    if (!anyRoute && !anyTrack) {
        return nullptr;
    }
    if (anyRoute) {
        for (const auto& source : sources_.sources()) {
            if (source->pureInTime()) {
                mix(std::hash<std::string>{}(source->kind() + "/" + source->name() + "/" + source->settingsToJson().dump()));
            }
        }
        for (const params::IParameter* q : params_.ordered()) {
            // the sources' and the response model's own settings are inputs of the signals the routes read
            if (q->path().starts_with("sources/") || q->path().starts_with("sonic/")) {
                for (std::size_t c = 0; c < q->componentCount(); ++c) mix(bits(q->baseComponent(c)));
            }
        }
    }
    const std::uint64_t recordKey = h;
    if (recordKey != routeRecord_.key) {
        const auto began = std::chrono::steady_clock::now();
        RouteRecord rec;
        rec.key = recordKey;
        rec.rate = 60.0;
        rec.samples = static_cast<std::size_t>(std::floor(duration * rec.rate)) + 2;
        ReplaySignals replay(*this);
        // What the replay touches that a play owns: every route's chain and last output, and the sources' finals
        // (`prepareRoutes` resets them). Put back afterwards, so recording changes nothing a play reads.
        const auto all = [](const params::ModRoute&) { return true; };
        const std::vector<params::ProcessorChain::State> chains = modulator_.chainStates(all);
        std::vector<float> outputs;
        for (const params::ModRoute& r : routes) outputs.push_back(r.lastOutput);
        std::vector<std::pair<params::IParameter*, std::vector<float>>> sourceFinals;
        for (params::IParameter* q : params_.ordered()) {
            if (q->path().starts_with("sources/")) {
                std::vector<float> v;
                for (std::size_t c = 0; c < q->componentCount(); ++c) v.push_back(q->finalComponent(c));
                sourceFinals.emplace_back(q, std::move(v));
            }
        }
        replay.begin(true, duration);
        const auto staging = [this](signals::SignalId id) {
            return std::any_of(stagingSignals_.begin(), stagingSignals_.end(),
                               [id](const auto& s) { return s.second == id; });
        };
        // a parameter is recorded when every route onto it is: one this replay cannot rebuild (a control, a state,
        // an entity, an envelope or random source, a set piece's beat) leaves the parameter on the live path
        for (const params::IParameter* q : inputs) {
            bool ok = true;
            std::vector<std::size_t> mine;
            for (std::size_t i = 0; i < routes.size(); ++i) {
                const params::ModRoute& r = routes[i];
                if (!r.enabled || r.targetParam != q) continue;
                const bool scalar = r.component <= 0;
                const bool depthOk = r.depthSource.empty() || r.depthMissing ||
                                     (r.depthId != signals::kInvalidSignal && r.depthId < replay.sampling().size());
                if (!replay.replays(r) || staging(r.sourceId) || !scalar || !depthOk) {
                    ok = false;
                    break;
                }
                mine.push_back(i);
            }
            if (!ok) continue;
            rec.recorded.push_back(q);
            for (const std::size_t i : mine) {
                RouteRecord::Lane lane;
                lane.route = i;
                lane.output.resize(rec.samples);
                if (!routes[i].depthSource.empty()) lane.depth.resize(rec.samples);
                rec.lanes.push_back(std::move(lane));
            }
        }
        rec.beats.resize(rec.samples);
        replay.reset();
        for (std::size_t k = 0; k < rec.samples; ++k) {
            const double t = static_cast<double>(k) / rec.rate;
            replay.build(t, k == 0 ? 0.0 : 1.0 / rec.rate);
            rec.beats[k] = replay.musicalBeats();
            for (RouteRecord::Lane& lane : rec.lanes) {
                const params::ModRoute& r = routes[lane.route];
                lane.output[k] = r.lastOutput;
                if (!lane.depth.empty()) {
                    const float d = r.depthMissing ? *r.depthDefault : replay.sampling().value(r.depthId);
                    lane.depth[k] = r.depthMin + (r.depthMax - r.depthMin) * d;
                }
            }
        }
        modulator_.restoreChainStates(all, chains);
        for (std::size_t i = 0; i < outputs.size() && i < modulator_.routes().size(); ++i) {
            modulator_.routes()[i].lastOutput = outputs[i];
        }
        for (auto& [q, v] : sourceFinals) {
            for (std::size_t c = 0; c < v.size(); ++c) q->setFinalComponent(c, v[c]);
        }
        log::info("route record: {} route(s) onto {} parameter(s) (ground and crowd) recorded over {:.1f} s in {:.0f} ms (ADR-1998, ADR-2225)",
                  rec.lanes.size(), rec.recorded.size(), duration,
                  std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count());
        routeRecord_ = std::move(rec);
    }
    return &routeRecord_;
}

void Engine::refreshTileMotion() {
    scene::Composition* comp = composition();
    if (comp == nullptr) {
        return;
    }
    const auto clear = [&] {
        if (tileMotionComposedKey_ != 0 || comp->tileMotion() != nullptr) {
            comp->setTileMotionSeries(nullptr);
        }
        tileMotionComposedKey_ = 0;
    };
    // A/B arm (bench and canaries): the ground as ADR-1964 left it, the bodies on the parameters' bases
    static const bool off = std::getenv("AVGEN_NO_TILE_MOTION") != nullptr;
    if (off) {
        comp->setTileMotionLive(false);
        clear();
        return;
    }
    if (mode_ != EngineMode::Offline) {
        comp->setTileMotionLive(true);
        clear();
        return;
    }
    comp->setTileMotionLive(false);
    const std::vector<params::IParameter*> inputs = comp->tileMotionParameters();
    const double duration = durationSeconds();
    if (inputs.empty() || !(duration > 0.0)) {
        clear();
        return;
    }
    const RouteRecord* const recp = ensureRouteRecord(routeRecordTargets(), duration);
    if (recp == nullptr) {
        clear();
        return;
    }
    // ---- composed onto the bases and the keys: cheap, redone when a base or a key moves
    const RouteRecord& rec = *recp;
    const std::uint64_t ck = recordedInputsKey(rec, inputs);
    if (ck == tileMotionComposedKey_ && comp->tileMotion() != nullptr) {
        return;
    }
    auto series = std::make_shared<scene::Composition::TileMotionSeries>();
    composeRecordedSeries(rec, inputs, ck, *series);
    tileMotionComposedKey_ = ck;
    comp->setTileMotionSeries(series->values.empty() ? nullptr : std::move(series));
}

// The parameters the one route record covers: the moving ground's and the navigated crowd's.
std::vector<params::IParameter*> Engine::routeRecordTargets() {
    std::vector<params::IParameter*> out;
    if (scene::Composition* comp = composition(); comp != nullptr) {
        out = comp->tileMotionParameters();
        for (params::IParameter* q : comp->crowdSimulationParameters()) {
            out.push_back(q);
        }
    }
    return out;
}

// What a composed series over `inputs` is a function of: the record, the bases, and the timeline's tracks on them.
std::uint64_t Engine::recordedInputsKey(const RouteRecord& rec, const std::vector<params::IParameter*>& inputs) const {
    const auto bits = [](float f) { return static_cast<std::uint64_t>(std::bit_cast<std::uint32_t>(f)); };
    std::uint64_t ck = rec.key;
    const auto cmix = [&ck](std::uint64_t v) { ck ^= v + 0x9e3779b97f4a7c15ull + (ck << 6) + (ck >> 2); };
    const auto isInput = [&inputs](const params::IParameter* q) {
        return q != nullptr && std::find(inputs.begin(), inputs.end(), q) != inputs.end();
    };
    for (const params::IParameter* q : inputs) {
        cmix(bits(q->baseComponent(0)));
    }
    cmix(timeline_.enabled ? 1u : 0u);
    for (const params::Track& tr : timeline_.tracks()) {
        if (!isInput(tr.param)) continue;
        cmix(std::hash<std::string>{}(tr.target));
        cmix(static_cast<std::uint64_t>(tr.component + 1) | (static_cast<std::uint64_t>(tr.mode) << 8u) |
             (static_cast<std::uint64_t>(tr.timeBase) << 16u) | (tr.enabled ? 1ull << 24u : 0u));
        cmix(std::bit_cast<std::uint64_t>(tr.loopLength));
        for (const params::Key& key : tr.keys) {
            cmix(std::bit_cast<std::uint64_t>(key.time));
            cmix(bits(key.value[0]));
            cmix(static_cast<std::uint64_t>(key.interp));
            cmix(bits(key.tangentIn[0]));
            cmix(bits(key.tangentOut[0]));
        }
    }
    return ck == 0 ? 1 : ck;
}

// Each of `inputs` the record or the timeline moves, as a play builds its final at every grid instant: the base, the
// timeline (ADR-018), then the routes in op order (ADR-900's depth). The others are left to their bases.
void Engine::composeRecordedSeries(const RouteRecord& rec, const std::vector<params::IParameter*>& inputs, std::uint64_t key,
                                   scene::ParamSeries& series) const {
    const std::vector<params::ModRoute>& routes = modulator_.routes();
    series.rate = rec.rate;
    series.key = key;
    for (const params::IParameter* q : inputs) {
        std::vector<const params::Track*> tracks;
        if (timeline_.enabled) {
            for (const params::Track& tr : timeline_.tracks()) {
                if (tr.enabled && tr.param == q && tr.component <= 0) tracks.push_back(&tr);
            }
        }
        std::vector<const RouteRecord::Lane*> lanes;
        for (const params::ModOp op : params::kModOpPriority) {
            for (const RouteRecord::Lane& lane : rec.lanes) {
                if (routes[lane.route].targetParam == q && routes[lane.route].op == op) lanes.push_back(&lane);
            }
        }
        const bool recorded = std::find(rec.recorded.begin(), rec.recorded.end(), q) != rec.recorded.end();
        if (!recorded || (lanes.empty() && tracks.empty())) {
            continue; // not moved, or moved by something the record cannot carry: the live path
        }
        const float lo = q->hardMin(0);
        const float hi = q->hardMax(0);
        const auto clamp = [lo, hi](float v) { return v < lo ? lo : (v > hi ? hi : v); };
        std::vector<float> values(rec.samples);
        for (std::size_t k = 0; k < rec.samples; ++k) {
            float v = q->baseComponent(0);
            for (const params::Track* tr : tracks) {
                const double at = tr->timeBase == params::TimeBase::Beats ? rec.beats[k]
                                                                          : static_cast<double>(k) / rec.rate;
                v = clamp(params::applyTrackMode(tr->mode, v, tr->evaluate(at)[0]));
            }
            for (const RouteRecord::Lane* lane : lanes) {
                const float full = params::applyModOp(routes[lane->route].op, v, lane->output[k]);
                v = clamp(lane->depth.empty() ? full : v + (full - v) * lane->depth[k]);
            }
            values[k] = v;
        }
        series.values.emplace_back(q, std::move(values));
    }
}

// ---- ADR-2225 amendment: the navigated crowd's parameters over the song -------------------------------------------------
//
// The crowd is the state after floor(t * 60) fixed steps, so what steers it (`crowds/<group>/speedScale`, `gather`,
// `density`) has to be a function of the step, not of the frame being drawn. Offline it is what a play would build at
// every instant of the 1/60 grid -- the base, the timeline's tracks (a beat-timed one on the song's beats), then the
// routes -- from the one route record (ADR-1998's, generalised); integrated routes were refused at bind. Live there is
// no seek and the crowd reads the live final.
void Engine::refreshCrowdMotion() {
    scene::Composition* comp = composition();
    if (comp == nullptr) {
        return;
    }
    if (mode_ != EngineMode::Offline) {
        comp->setCrowdLive(true);
        if (crowdSeriesKey_ != 0) {
            comp->setCrowdSeries(nullptr);
            crowdSeriesKey_ = 0;
        }
        crowdSeriesComp_ = comp;
        return;
    }
    comp->setCrowdLive(false);
    const std::vector<params::IParameter*> inputs = comp->crowdSimulationParameters();
    const RouteRecord* const rec = inputs.empty() ? nullptr : ensureRouteRecord(routeRecordTargets(), durationSeconds());
    std::uint64_t key = 0;
    if (rec != nullptr) {
        key = recordedInputsKey(*rec, inputs);
    }
    if (key == crowdSeriesKey_ && comp == crowdSeriesComp_) {
        return;
    }
    crowdSeriesKey_ = key;
    crowdSeriesComp_ = comp;
    if (rec == nullptr) {
        comp->setCrowdSeries(nullptr);
        return;
    }
    // A route the record cannot rebuild (a control, a state or an entity as its source) cannot steer a crowd that is
    // replayed: say so once, and the parameter stays on its base.
    for (const params::ModRoute& r : modulator_.routes()) {
        if (r.enabled && r.targetParam != nullptr && std::find(inputs.begin(), inputs.end(), r.targetParam) != inputs.end() &&
            std::find(rec->recorded.begin(), rec->recorded.end(), r.targetParam) == rec->recorded.end() &&
            modulator_.firstReport("crowd-unrecorded|" + r.source + "|" + r.target)) {
            log::warn("crowd: the route {} -> {} cannot be replayed over the song (its source is not a pure function of "
                      "time), so '{}' stays on its base offline", r.source, r.target, r.target);
        }
    }
    auto series = std::make_shared<scene::ParamSeries>();
    composeRecordedSeries(*rec, inputs, key, *series);
    comp->setCrowdSeries(series->values.empty() ? nullptr : std::move(series));
}

void Engine::replayControl(double target) {
    const double fps = renderSettings().fps > 0.0 ? renderSettings().fps : 60.0;
    ReplaySignals replay(*this);
    replay.begin(isPlaying(), durationSeconds());
    replay.withoutRoutes();
    replay.reset();
    modulator_.resetState();
    sources_.reset();
    const auto frames = static_cast<std::uint64_t>(std::floor(std::max(target, 0.0) * fps + 1e-6));
    const std::uint64_t from = firstReplayed(frames, fps);
    states_.reset(params_, presets_, static_cast<double>(from) / fps, &runWrites_);
    signals::SignalBus scratch = bus_;
    // The finals a step must reset are the ones the routes write (everything else is never moved off its base by
    // this replay); resetting all ~4,000 of them every step was a third of the replay's cost.
    std::vector<params::IParameter*> targets;
    for (const params::ModRoute& r : modulator_.routes()) {
        if (r.targetParam != nullptr) {
            targets.push_back(r.targetParam);
        }
    }
    // ...and the ones the sources read (a macro's knob, a source's settings), whose finals a preset's base moves.
    for (params::IParameter* p : params_.ordered()) {
        if (p->path().starts_with("macros/") || p->path().starts_with("sources/")) {
            targets.push_back(p);
        }
    }
    std::sort(targets.begin(), targets.end());
    targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
    std::vector<params::IParameter*> sourceParams; // ADR-1573: the knobs the sources read, restored for the landing
    for (params::IParameter* p : params_.ordered()) {
        if (p->path().starts_with("macros/") || p->path().starts_with("sources/")) {
            sourceParams.push_back(p);
        }
    }
    std::vector<std::vector<float>> sourceKnobs;
    // Through the frame at the target itself: the landing update that follows a seek runs at dt 0 (a render's first
    // tick after its seek), so it re-derives the outputs without stepping any integral, timer or transition again.
    core::replayBegins(replayControl_, frames + 1 - from);
    for (std::uint64_t k = from; k <= frames && core::replayProceeds(replayControl_); ++k) {
        const double now = static_cast<double>(k) / fps;
        const double dt = k == 0 ? 0.0 : 1.0 / fps;
        replay.build(now, dt);
        scratch.clearEvents();
        const signals::SignalBus& built = replay.bus();
        for (std::size_t i = 0; i < built.size() && i < scratch.size(); ++i) {
            const auto id = static_cast<signals::SignalId>(i);
            if (built.event(id)) {
                scratch.setEvent(id, true, built.value(id));
            } else {
                scratch.set(id, built.value(id));
            }
        }
        // What the world sent, as a frame that plays is told it (ADR-3256): the composition has been replayed to the target by now. Set pieces
        // are remembered for a minute, contacts for the whole piece.
        for (const signals::SignalId id : stagingEventsBefore(now, dt)) {
            scratch.setEvent(id, true, 1.0f);
        }
        for (const auto& [id, strength] : contactEventsBefore(now, dt)) {
            scratch.setEvent(id, true, strength);
        }
        const SignalClock& clock = replay.state();
        signals::SourceContext ctx;
        ctx.time = FrameTime{now, dt, k};
        ctx.audioPosition = now;
        ctx.audioDuration = durationSeconds();
        ctx.playing = isPlaying();
        ctx.beatPhase = static_cast<float>(clock.beatPhase);
        ctx.musicalBeats = clock.haveClockBeats ? meter().beats(clock.clockBeats) : 0.0;
        ctx.tempoBpm = static_cast<float>(replay.lastBpm());
        ctx.beatEvent = replay.lastPulse();
        sources_.update(scratch, ctx);
        BeatInfo beat;
        beat.beatPulse = scratch.event(timeSignals_.beatPulse);
        beat.barPhase = scratch.value(timeSignals_.barPhase);
        beat.phrasePulse = scratch.event(timeSignals_.phrasePulse);
        beat.sectionPhase = scratch.value(timeSignals_.sectionPhase);
        beat.onset = scratch.event(audioSignals_.onset);
        beat.onsetStrength = scratch.value(audioSignals_.onsetStrength);
        const double bpm = ctx.tempoBpm > 1.0f ? static_cast<double>(ctx.tempoBpm) : 120.0;
        beat.beatSeconds = 60.0 / bpm;
        beat.barSeconds = beat.beatSeconds * static_cast<double>(meter().beatsPerBar);
        states_.update(now, dt, scratch, beat, params_, presets_, &runWrites_);
        scratch.set(stateProgressSignal_, states_.progress());
        scratch.set(stateIndexSignal_, static_cast<float>(std::max(0, states_.currentIndex())));
        for (params::IParameter* p : targets) {
            p->resetFinal();
        }
        modulator_.applyRoutes(scratch, params_, dt);
        // ADR-1573: a source publishes the knob a frame late (it reads the finals the last frame's routes wrote), so
        // the landing frame must find the knobs as frame target-1 left them, not as the replay's last step (the
        // target itself, re-derived by the landing at dt 0) wrote them.
        if (k + 1 == frames) {
            sourceKnobs.clear();
            for (params::IParameter* p : sourceParams) {
                std::vector<float> v(p->componentCount());
                for (std::size_t c = 0; c < v.size(); ++c) {
                    v[c] = p->finalComponent(c);
                }
                sourceKnobs.push_back(std::move(v));
            }
        }
    }
    if (frames >= 1 && sourceKnobs.size() == sourceParams.size()) {
        for (std::size_t i = 0; i < sourceParams.size(); ++i) {
            for (std::size_t c = 0; c < sourceKnobs[i].size(); ++c) {
                sourceParams[i]->setFinalComponent(c, sourceKnobs[i][c]);
            }
        }
    }
    ++stats_.controlReplays;
}

// ---- the look pickers (ADR-3392) --------------------------------------------------------------

LookFrame Engine::lookFrame(double seconds, double dt, bool step) {
    if (lookSignals_ == nullptr) {
        lookSignals_ = std::make_unique<LookSignals>(*this);
    }
    LookFrame frame;
    frame.seconds = seconds;
    frame.dt = dt;
    frame.step = step;
    // A live input, a clock somebody else keeps, a live scene with no song in it, and a take: none is a function of song
    // time. An offline render of a live scene plays its own transport, which is.
    frame.song = input_ == nullptr && !liveSonic_.running() && takeRun_ == nullptr && !midiClockActive_ &&
                 !(mode_ == EngineMode::Live && liveTempo());
    frame.take = takeRun_ != nullptr;
    if (frame.song) {
        std::uint64_t key = replaySignalKey(true);
        // The settings of the sources a trigger may hear.
        for (const auto& source : sources_.sources()) {
            const auto outputs = source->outputs();
            if (source->pureInTime() &&
                std::any_of(outputs.begin(), outputs.end(), [&](const std::string& s) { return lookPickers_.listensTo(s); })) {
                key ^= std::hash<std::string>{}(source->name() + "/" + source->settingsToJson().dump()) + 0x9e3779b97f4a7c15ull + (key << 6) + (key >> 2);
            }
        }
        frame.songKey = key ^ bus_.size();
    }
    frame.bus = &bus_;
    frame.signals = lookSignals_.get();
    frame.timeline = &timeline_;
    return frame;
}

bool Engine::lookSignalInSong(std::string_view signal) {
    if (lookSignals_ == nullptr) {
        lookSignals_ = std::make_unique<LookSignals>(*this);
    }
    return lookSignals_->rebuilds(signal);
}

bool Engine::saveFavouriteLook(std::string_view picker) {
    if (!lookPickers_.saveFavourite(picker)) {
        return false;
    }
    noteAuthoredWriteWithoutUndo();
    return true;
}

void Engine::setLookPickers(std::vector<params::LookPickerSpec> specs) {
    lookPickers_.set(std::move(specs), params_);
    rebind(); // the timeline's tracks on the pickers' parameters
}

// ---- playing while an agent works (ADR-3342) --------------------------------------------------

void Engine::setAgentWriter(bool held) {
    agentWriter_ = held;
    if (held) {
        performance_.begin(params_, runWrites_); // at once: nothing played from here reaches the project
    }
}

void Engine::setAgentTransaction(bool open) {
    agentTransaction_ = open;
    if (open) {
        performance_.begin(params_, runWrites_);
    } else {
        agentCall_ = std::chrono::steady_clock::now(); // the quiet time runs from the end
    }
}

void Engine::noteAgentCall() {
    agentCall_ = std::chrono::steady_clock::now();
    performance_.begin(params_, runWrites_);
}

bool Engine::playingHeard() const {
    if (!performance_.active()) {
        return false;
    }
    if (performance_.holding() || harmonyKeysHeld_) {
        return true;
    }
    for (signals::SignalId id = 0; id < bus_.size(); ++id) {
        const std::string_view name = bus_.info(id).name;
        if (name.starts_with("control.")) {
            const control::ChannelRest* rest = controlHub_.map().restFor(name.substr(8));
            if (std::abs(bus_.value(id) - (rest != nullptr ? rest->rest : 0.0f)) > 1.0e-3f) {
                return true;
            }
        } else if (liveSonic() && ((name == "response.level" && bus_.value(id) > 1.0e-3f) ||
                                   (name == "notes.active" && bus_.value(id) > 0.5f))) {
            return true;
        }
    }
    return false;
}

bool Engine::liveReachesPiece() const {
    return performance_.active() &&
           (!performance_.empty() || controlHub_.messagesApplied() > 0 || (input_ != nullptr && liveSonic()));
}

namespace {

// The copy at `position`, as a render sees it.
void evaluateAt(Engine& engine, double position, int width, int height) {
    FixedStepClock clock(std::max(engine.renderSettings().fps, 1.0));
    clock.restartAt(position);
    engine.setViewport(width, height);
    engine.update(engine.tick(clock));
}

} // namespace

SeenCopy::SeenCopy() = default;

SeenCopy::~SeenCopy() {
    if (worker.joinable()) {
        worker.join();
    }
}

std::string SeenCopy::collect() {
    if (!job || building.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        return {};
    }
    worker.join();
    std::string error = std::move(job->error);
    retire(std::move(engine));
    engine = std::move(job->engine);
    project = jobProject;
    scene = jobScene;
    serial = jobSerial;
    at = std::chrono::steady_clock::now();
    job.reset();
    return error;
}

void SeenCopy::retire(std::unique_ptr<Engine> old) {
    std::erase_if(retiring, [](const std::future<void>& f) {
        return f.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    });
    if (old) {
        retiring.push_back(std::async(std::launch::async, [dead = std::move(old)]() mutable { dead.reset(); }));
    }
}

std::uint64_t Engine::seenCopiesStarted() const { return seen_ ? seen_->started : 0; }

std::optional<std::shared_future<void>> Engine::takeSeenPending() {
    return std::exchange(seenPending_, std::nullopt);
}

Engine& Engine::seenByAgent() {
    if (personReading_ || !playingHeard()) {
        return *this;
    }
    if (!seen_) {
        seen_ = std::make_unique<SeenCopy>();
    }
    SeenCopy& s = *seen_;
    if (const std::string error = s.collect(); !error.empty()) {
        throw std::runtime_error(fmt::format("the scene could not be read without the live playing: {}", error));
    }
    const bool current = s.engine && s.project == revisions_.project && s.scene == revisions_.scene;
    // Owed: one made since the call asked will do, though the person has edited again since. One made before it will
    // not: it may lack the caller's own last edit.
    const bool owed = seenOwedSince_ && s.serial > *seenOwedSince_;
    if (s.engine && (owed || (current && std::chrono::steady_clock::now() - s.at < std::chrono::seconds(2)))) {
        return *s.engine;
    }
    if (!s.job) {
        startSeenCopy(current);
    }
    seenPending_ = s.building;
    throw std::runtime_error("the scene is being read without the live playing; ask again in a moment");
}

void Engine::startSeenCopy(bool current) {
    SeenCopy& s = *seen_;
    auto job = std::make_shared<SeenCopy::Job>();
    s.job = job;
    s.building = job->done.get_future().share();
    s.jobProject = revisions_.project;
    s.jobScene = revisions_.scene;
    s.jobSerial = ++s.started;
    const double position = transport().snapshot().positionSeconds;
    const int width = renderSettings().width;
    const int height = renderSettings().height;
    if (current) {
        // Nothing was edited: the copy it has is brought to now.
        s.worker = std::thread([job, engine = std::move(s.engine), position, width, height]() mutable {
            try {
                evaluateAt(*engine, position, width, height);
                job->engine = std::move(engine);
            } catch (const std::exception& e) {
                job->error = e.what();
            }
            job->done.set_value();
        });
        return;
    }
    static std::atomic<std::uint64_t> serial{0};
    std::error_code ec;
    std::filesystem::path copy = std::filesystem::temp_directory_path(ec) /
                                 fmt::format("avgen-seen-{}-{}.json", static_cast<long long>(::getpid()), ++serial);
    // The document is taken here, as the project stands; writing it out and loading it are the worker's.
    nlohmann::json doc = projectDocumentImpl(copy, true, nullptr, true);
    s.worker = std::thread([job, doc = std::move(doc), copy = std::move(copy), position, width, height] {
        std::error_code removed;
        try {
            if (auto wrote = api::writeFileAtomic(copy, doc.dump(2) + "\n"); !wrote) {
                job->error = wrote.error().message;
            } else {
                auto fresh = std::make_unique<Engine>(EngineMode::Offline);
                fresh->setLiveControl(false);
                if (auto loaded = fresh->loadProject(copy); !loaded) {
                    job->error = loaded.error().message;
                } else {
                    evaluateAt(*fresh, position, width, height);
                    job->engine = std::move(fresh);
                }
            }
        } catch (const std::exception& e) {
            job->error = e.what();
        }
        std::filesystem::remove(copy, removed);
        job->done.set_value();
    });
}

void Engine::servicePlayingApart() {
    const bool recent = agentCall_ && std::chrono::duration<double>(std::chrono::steady_clock::now() - *agentCall_).count() <
                                          agentQuietSeconds_;
    if (agentWriter_ || agentTransaction_ || recent) {
        performance_.begin(params_, runWrites_);
    } else if (performance_.active()) {
        agentCall_.reset();
        if (seen_) {
            seen_->retire(std::move(seen_->engine));
            seen_->jobProject = ~std::uint64_t{0}; // a copy still being built is of the playing that has ended
        }
        playedApart_.result = performance_.end(params_, runWrites_);
        ++playedApart_.count;
        heldBack_ = 0;
        controlHub_.mapper().resetPickup(); // a base may not be where its knob left it
    }
}

// ---- the interactive seek -------------------------------------------------------------------

void Engine::requestSeek(double seconds, bool gestureHeld) {
    // The cheap half, now. This is what draws the playhead and what every readout in the
    // application means by "where are we": the transport's own arithmetic plus the timeline clock.
    // Both were already set inside `seekSeconds`; taking them out of it and doing them here is the
    // whole of the immediate response, and it costs nothing measurable.
    const double target = transport_.seek(seconds);
    if (player_) {
        player_->seekSeconds(target);
    }
    timelineClock_.seconds = target;
    seekRequestSeconds_ = target;
    seekGestureHeld_ = gestureHeld;
    seekPending_ = true;
    if (interactiveSeekBudgetMs_ <= 0.0) {
        // The budget is zero everywhere except the live editor, so every other caller -- an offline
        // render, a test, the control hub -- gets exactly what it got before: the whole seek, on
        // this frame, in this call. A deferral that could reach a deterministic render would make
        // what the render contains a function of a wall clock.
        seekSeconds(target);
        seekEvaluatedSeconds_ = target;
        seekPending_ = false;
    }
}

bool Engine::serviceSeekRequest(double elapsedMs) {
    if (!seekPending_) {
        return false;
    }
    if (!scene::advanceSeekDeferral(seekDeferral_, seekRequestSeconds_, seekEvaluatedSeconds_,
                                    seekGestureHeld_, elapsedMs)) {
        return false;
    }
    const auto start = std::chrono::steady_clock::now();
    seekSeconds(seekRequestSeconds_);
    seekDeferral_.lastMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    seekEvaluatedSeconds_ = seekRequestSeconds_;
    seekPending_ = false;
    return true;
}

bool Engine::isPlaying() const { return transport_.isPlaying(); }

// ADR-3395
void Engine::updateWaveform(double renderTime) {
    if (input_ == nullptr) {
        if (audioFile_ != nullptr) {
            waveformReader_.read(*audioFile_, renderTime, waveform_);
        } else if (!waveform_.silent) {
            waveform_.clear();
        }
        return;
    }
    const audio::StereoHistory& history = input_->history();
    const std::int64_t now = sourceClockNs();
    if (history.written() != waveformWritten_) {
        waveformWritten_ = history.written();
        waveformGrewNs_ = now;
    }
    constexpr std::int64_t kStoppedNs = 250'000'000; // a device that delivers nothing for this long is not heard
    if (waveformWritten_ > 0 && input_->connected() && now - waveformGrewNs_ < kStoppedNs) {
        waveformReader_.read(history, input_->sampleRate(), waveform_);
    } else if (!waveform_.silent) {
        waveform_.clear();
    }
    bus_.set(audioSignals_.stereo, waveform_.stereo); // the analysis of a live input is mono
}

double Engine::positionSeconds() const {
    if (input_) {
        // Live capture has no timeline to be positioned on: "now" is how much has been captured, and
        // that is what every meter and readout in the application means by it.
        return input_->sampleRate() > 0 ? static_cast<double>(input_->framesCaptured()) / input_->sampleRate() : 0.0;
    }
    return transport_.positionSeconds();
}

double Engine::audioDurationSeconds() const { return audioFile_ ? audioFile_->durationSeconds() : 0.0; }

double Engine::durationSeconds() const { return transport_.durationSeconds(); }

std::pair<audio::TempoProvenance, double> Engine::resolvedTempo() const {
    return resolvedTempo(clock_, midiClockActive_);
}

std::pair<audio::TempoProvenance, double> Engine::resolvedTempo(const SignalClock& clock, bool midiActive) const {
    // The precedence chain, and the only copy of it. Highest first; each arm returns immediately,
    // so a lower source can never overwrite a higher one. That is the whole point -- an import
    // must not silently replace a tempo the artist typed, and making it structural beats making it
    // a rule somebody has to remember.
    if (liveTempo()) { // ADR-3359: its own short chain -- a clock, else the transport
        if (midiActive) {
            return {audio::TempoProvenance::ExternalClock, clock.live.fromClock ? clock.live.shownBpm
                                                                                : controlHub_.midiClock().bpm()};
        }
        if (tempoOverride_.available) {
            return {audio::TempoProvenance::UserOverride, tempoOverride_.bpm};
        }
        return {audio::TempoProvenance::TransportDefault, kDefaultLiveBpm};
    }
    if (tempoOverride_.available) {
        return {audio::TempoProvenance::UserOverride, tempoOverride_.bpm};
    }
    if (midiActive) {
        if (const double bpm = controlHub_.midiClock().bpm(); bpm > 0.0) {
            return {audio::TempoProvenance::ExternalClock, bpm};
        }
    }
    if (embeddedTempo_.available) {
        return {audio::TempoProvenance::EmbeddedMetadata, embeddedTempo_.bpm};
    }
    // ADR-1581: a beat feed's stem has its own tempo (the mix's frames carry the mix's).
    if (input_ == nullptr && (!grid_.sourceKey.empty() || !grid_.stored.empty()) && grid_.beats.tempoBpm > 0.0f) {
        return {audio::TempoProvenance::Detected, static_cast<double>(grid_.beats.tempoBpm)};
    }
    if (clock.hasFrame && clock.latest.tempoBpm > 0.0f) {
        return {audio::TempoProvenance::Detected, static_cast<double>(clock.latest.tempoBpm)};
    }
    return {audio::TempoProvenance::None, 0.0};
}

audio::AudioTempo Engine::tempo() const {
    // `resolvedTempo()` decides; this only dresses the answer with the diagnostics belonging to
    // whichever source won. Not a second precedence chain -- there is exactly one.
    const auto [source, bpm] = resolvedTempo();
    switch (source) {
    case audio::TempoProvenance::UserOverride:
        return tempoOverride_;
    case audio::TempoProvenance::EmbeddedMetadata:
        return embeddedTempo_;
    case audio::TempoProvenance::ExternalClock:
        return audio::AudioTempo{
            .available = true, .bpm = bpm, .source = source, .confidence = 1.0};
    case audio::TempoProvenance::Detected:
        return audio::AudioTempo{.available = true,
                                 .bpm = bpm,
                                 .source = source,
                                 .confidence = static_cast<double>(clock_.latest.tempoConfidence)};
    case audio::TempoProvenance::TransportDefault:
        return audio::AudioTempo{.available = true, .bpm = bpm, .source = source, .confidence = 1.0};
    case audio::TempoProvenance::None:
        break;
    }
    return {};
}

void Engine::setTempoOverride(double bpm) {
    if (!(bpm >= audio::kMinPlausibleBpm && bpm <= audio::kMaxPlausibleBpm)) {
        log::warn("tempo override {:g} ignored: outside {:g}..{:g} bpm", bpm, audio::kMinPlausibleBpm,
                  audio::kMaxPlausibleBpm);
        return;
    }
    tempoOverride_ = audio::AudioTempo{.available = true,
                                       .bpm = bpm,
                                       .source = audio::TempoProvenance::UserOverride,
                                       .confidence = 1.0};
    log::info("tempo override set to {:g} bpm", bpm);
    if (beatAnchor_) {
        rebuildFeeds(); // ADR-1783: the manual grid at the new tempo
    }
    refreshTransport();
}

void Engine::markBeat(int beatsAfterBarStart) {
    if (liveTempo() && beatsAfterBarStart >= 0) {
        pendingBeatMark_ = beatsAfterBarStart;
    }
}

void Engine::tapTempo() { tapTempoAt(controlHub_.clockSeconds()); }

void Engine::tapTempoAt(double seconds) {
    if (!liveTempo() || midiClockActive_) {
        return;
    }
    constexpr double kRunEnds = 2.0; // a longer wait starts again (30 bpm)
    if (!taps_.empty() && seconds - taps_.back() < 60.0 / audio::kMaxPlausibleBpm && seconds >= taps_.back()) {
        return; // a bounce
    }
    if (taps_.empty() || seconds < taps_.back() || seconds - taps_.back() > kRunEnds) {
        taps_ = {seconds};
        tapBeats_ = 0;
        markBeat(0);
        return;
    }
    taps_.push_back(seconds);
    if (taps_.size() > 8) {
        taps_.erase(taps_.begin());
    }
    ++tapBeats_;
    const double period = (taps_.back() - taps_.front()) / static_cast<double>(taps_.size() - 1);
    const double bpm = std::round(600.0 / period) / 10.0;
    if (bpm >= audio::kMinPlausibleBpm && bpm <= audio::kMaxPlausibleBpm) {
        setTempoOverride(bpm);
    }
    markBeat(tapBeats_);
}

void Engine::setBeatAnchor(double seconds) {
    if (!std::isfinite(seconds) || seconds < 0.0) {
        log::warn("beat anchor {:g} ignored: not a time in the project", seconds);
        return;
    }
    if (!tempoOverride_.available) {
        const double bpm = resolvedTempo().second;
        if (!(bpm >= audio::kMinPlausibleBpm && bpm <= audio::kMaxPlausibleBpm)) {
            log::warn("beat anchor ignored: there is no tempo to mark a beat of (set one first)");
            return;
        }
        tempoOverride_ = audio::AudioTempo{
            .available = true, .bpm = bpm, .source = audio::TempoProvenance::UserOverride, .confidence = 1.0};
    }
    beatAnchor_ = seconds;
    log::info("beat marked at {:.3f} s: the manual beat clock runs at {:g} bpm", seconds, tempoOverride_.bpm);
    rebuildFeeds();
    refreshTransport();
}

void Engine::clearBeatAnchor() {
    if (!beatAnchor_) {
        return;
    }
    beatAnchor_.reset();
    log::info("beat mark cleared; the beat clock returns to the analysed grid");
    rebuildFeeds();
    refreshTransport();
}

void Engine::clearTempoOverride() {
    if (!tempoOverride_.available) {
        return;
    }
    tempoOverride_ = {};
    const bool hadAnchor = beatAnchor_.has_value();
    beatAnchor_.reset(); // ADR-1783: a mark is a beat of the override's tempo; it goes with it
    log::info("tempo override cleared; tempo returns to {}",
              audio::tempoProvenanceName(tempo().source));
    if (hadAnchor) {
        rebuildFeeds();
    }
    refreshTransport();
}

bool Engine::projectIsLive() const {
    return sonic_ != nullptr && sonic_->live;
}

void Engine::refreshTransport() {
    // The project's length is the longest thing in it. A sequence that runs past its audio is a
    // sequence that should play to its end, and a project with no audio at all still has a length.
    double duration = audioDurationSeconds();
    duration = std::max(duration, sequence_.duration());
    duration = std::max(duration, timeline_.durationSeconds());
    // ADR-1342: a live project plays on past that length (its camera tracks are authored loops) instead of parking
    // at the end of its longest track -- Glitch Signal's camera stopped after 30 s of a projection. Before the
    // duration, so the new duration does not clamp an endless playhead back.
    transport_.setEndless(projectIsLive());
    transport_.setDuration(duration);
    // The tempo is for the bars/beats readout and for beat stepping with no analyzed grid. It comes
    // from wherever the beat clock came from this frame, so the display cannot disagree with the
    // signals -- and so does where bar 1 begins (ADR-896): the second the meter's downbeat falls on.
    const analysis::Meter m = meter();
    double origin = 0.0;
    if (!grid_.empty()) { // ADR-1581
        origin = analysis::secondsAtClockBeats(grid_.beats.beatTimes, grid_.beatSeconds(),
                                               static_cast<double>(m.downbeat));
    }
    transport_.setTempo(resolvedTempo().second, m.beatsPerBar, origin);
    // The project's frame rate *is* the render settings' frame rate. Not a second one: the frames a
    // person steps through have to be the frames the project exports, and two numbers that are
    // nearly always equal are two numbers that will one day not be.
    transport_.setFrameRate(FrameRate::fromFps(render_.fps));
}

Result<void> Engine::syncAudioToTransport(bool seekDevice) {
    if (!player_ || !player_->hasSource()) {
        audioFollowing_ = false;
        return {};
    }
    // Audio follows at unit rate and is silent otherwise. `AudioPlayer` has no rate control, and
    // ADR-102 refuses to fake one: a device left running at 1x under a 2x transport drifts a second
    // out every second, which is worse than silence and much harder to notice.
    const bool wants = transport_.isPlaying() && transport_.rate() == 1.0;
    if (seekDevice) {
        player_->seekSeconds(transport_.positionSeconds());
    }
    if (wants == audioFollowing_) {
        return {};
    }
    audioFollowing_ = wants;
    if (!wants) {
        player_->pause();
        return {};
    }
    if (auto r = player_->play(); !r) {
        // The transport keeps playing: the visuals are not hostage to a device that would not
        // start, and a piece running silently is a better answer than nothing happening at all.
        audioFollowing_ = false;
        return r;
    }
    return {};
}

void Engine::stepFrames(std::int64_t frames) {
    if (frames == 0) {
        return;
    }
    // Through the transport's own arithmetic for *where*, and through seekSeconds for *everything
    // else that has to move with it*.
    const double target =
        transport_.secondsOfFrame(transport_.frameOf(transport_.positionSeconds()) + frames);
    seekSeconds(target);
}

double Engine::beatBoundary(double fromSeconds, int direction) const {
    if (direction == 0) {
        return fromSeconds;
    }
    // The analyzed grid first: it is where the beats actually are, as opposed to where a constant
    // tempo says they ought to be, and a piece that breathes is exactly where that difference shows.
    if (!grid_.empty()) { // ADR-1581: the beat clock's grid
        const auto& beats = grid_.beats.beatTimes;
        {
            constexpr double kNudge = 1e-3; // so "next" from exactly on a beat is the following one
            if (direction > 0) {
                for (const float t : beats) {
                    if (static_cast<double>(t) > fromSeconds + kNudge) {
                        return static_cast<double>(t);
                    }
                }
                return fromSeconds;
            }
            double best = fromSeconds;
            bool found = false;
            for (const float t : beats) {
                if (static_cast<double>(t) < fromSeconds - kNudge) {
                    best = static_cast<double>(t);
                    found = true;
                } else {
                    break;
                }
            }
            return found ? best : fromSeconds;
        }
    }
    const double bpm = transport_.tempoBpm();
    if (!(bpm > 0.0)) {
        return fromSeconds; // no grid and no tempo: a beat step has nothing to step to
    }
    const double beatSeconds = 60.0 / bpm;
    const double beat = fromSeconds / beatSeconds;
    const double next = direction > 0 ? std::floor(beat + 1e-6) + 1.0 : std::ceil(beat - 1e-6) - 1.0;
    return std::max(0.0, next * beatSeconds);
}

double Engine::markerBoundary(double fromSeconds, int direction, bool sectionsOnly) const {
    if (direction == 0) {
        return fromSeconds;
    }
    constexpr double kNudge = 1e-3;
    double best = fromSeconds;
    bool found = false;
    for (const seq::Marker& marker : sequence_.markers) {
        if (marker.kind == seq::MarkerKind::Beat) {
            continue;
        }
        if (sectionsOnly && marker.kind != seq::MarkerKind::Section) {
            continue;
        }
        if (direction > 0) {
            if (marker.timeSeconds > fromSeconds + kNudge && (!found || marker.timeSeconds < best)) {
                best = marker.timeSeconds;
                found = true;
            }
        } else if (marker.timeSeconds < fromSeconds - kNudge && (!found || marker.timeSeconds > best)) {
            best = marker.timeSeconds;
            found = true;
        }
    }
    return found ? best : fromSeconds;
}

void Engine::stepMarkers(int direction, bool sectionsOnly) {
    // A piece with no section markers gets every marker instead. Shift+arrow going nowhere at all
    // would read as a broken key rather than as "this song has no sections".
    const bool anySections =
        sectionsOnly && std::any_of(sequence_.markers.begin(), sequence_.markers.end(),
                                    [](const seq::Marker& m) {
                                        return m.kind == seq::MarkerKind::Section;
                                    });
    const double target =
        markerBoundary(transport_.positionSeconds(), direction, sectionsOnly && anySections);
    if (target != transport_.positionSeconds()) {
        seekSeconds(target);
    }
}

void Engine::stepBeats(int beats) {
    if (beats == 0) {
        return;
    }
    double position = transport_.positionSeconds();
    const int direction = beats > 0 ? 1 : -1;
    for (int i = 0; i < std::abs(beats); ++i) {
        const double next = beatBoundary(position, direction);
        if (next == position) {
            break; // ran out of grid
        }
        position = next;
    }
    seekSeconds(position);
}

void Engine::setVolume(float volume) {
    if (player_) {
        player_->setVolume(volume);
    }
}

float Engine::volume() const { return player_ ? player_->volume() : 1.0f; }

Result<void> Engine::useAudioInput(const std::string& deviceName) {
    if (mode_ != EngineMode::Live) {
        return fail("live audio input needs the live engine");
    }
    inputSelector_ = deviceName;
#if defined(__APPLE__)
    // ADR-1522: with sources to analyse, the device is opened through the Core Audio backend, which captures every
    // channel of every input stream. With none it is the plain miniaudio path, exactly as it always was (the owner's
    // BlackHole 2ch workflow).
    if (wantsMultichannelPath()) {
        std::string uid;
        for (const audio::AudioDeviceInfo& d : audio::listCaptureDevices()) {
            const bool match = deviceName.empty() ? d.isDefault : (d.id == deviceName || d.name == deviceName);
            if (match) {
                uid = d.id;
                break;
            }
        }
        if (uid.empty()) {
            // The name substring the plain path accepts, so a saved "BlackHole" still finds "BlackHole 16ch".
            std::string lower = deviceName;
            std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return std::tolower(c); });
            for (const audio::AudioDeviceInfo& d : audio::listCaptureDevices()) {
                std::string name = d.name;
                std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return std::tolower(c); });
                if (!lower.empty() && name.find(lower) != std::string::npos) {
                    uid = d.id;
                    break;
                }
            }
        }
        if (uid.empty()) {
            return fail("no capture device matches '{}'", deviceName);
        }
        if (auto r = useAudioInputBackend(std::make_unique<audio::CoreAudioCapture>(uid)); !r) {
            return r;
        }
        inputSelector_ = deviceName;
        return {};
    }
#endif
    auto input = std::make_unique<audio::AudioInput>();
    input->setSources(inputSources_); // ADR-1521: before the open, so its taps exist from the first block
    input->setMainChannels(inputMain_);
    if (auto r = input->open(deviceName); !r) {
        return r;
    }
    return adoptAudioInput(std::move(input));
}

Result<void> Engine::useAudioInputBackend(std::unique_ptr<audio::CaptureBackend> backend) {
    if (mode_ != EngineMode::Live) {
        return fail("live audio input needs the live engine");
    }
    auto input = std::make_unique<audio::AudioInput>();
    input->setSources(inputSources_);
    input->setMainChannels(inputMain_);
    if (auto r = input->openBackend(std::move(backend)); !r) {
        return r;
    }
    return adoptAudioInput(std::move(input));
}

void Engine::setInputTap(audio::InputTap* tap) {
    inputTap_ = tap;
    if (input_) {
        input_->setTap(tap);
    }
}

Result<void> Engine::adoptAudioInput(std::unique_ptr<audio::AudioInput> input) {
    liveFeeds_.reset(); // ADR-1580: reads `channels_`
    channels_.reset(); // reads the old input's streams: goes first
    runner_.reset();
    if (player_) {
        player_->pause();
    }
    analyzerConfig_.sampleRate = input->sampleRate();
    runner_ = std::make_unique<analysis::AnalysisRunner>(analyzerConfig_, input->analysisStream());
    startRunner();
    input_ = std::move(input);
    input_->setTap(inputTap_);
    inputStopped_ = false;
    rebuildChannelAnalysis({}); // a new device: nothing carries over
    // The project's song is not played over the input, and stays the project's (`audioClips_`, what a save writes).
    setSongAside();
    clock_.music.reset();
    clock_.hasFrame = false;
    clock_.beatPhase = 0.0;
    clock_.beatCount = 0;
    clock_.lastAnalysisBeatCount = 0;
    clock_.haveClockBeats = false;
    clock_.live = {};
    clock_.lastPhraseIndex = SignalClock::kNoIndex;
    log::info("live audio input '{}' at {} Hz", input_->deviceName(), input_->sampleRate());
    return {};
}

void Engine::stopAudioInput() {
    if (!input_) {
        return;
    }
    liveFeeds_.reset(); // ADR-1580: reads `channels_`
    channels_.reset();
    runner_.reset();
    input_.reset();
    clock_.music.reset();
    clock_.hasFrame = false;
    audioSignals_.publishSilence(bus_);
    for (const signals::StemSignals& s : inputSignals_) {
        s.publishInactive(bus_);
    }
    std::fill(inputActive_.begin(), inputActive_.end(), 0);
    restoreSong();
}

void Engine::setInputSources(std::vector<audio::InputSource> wanted) {
    std::vector<std::string> taken;
    for (audio::InputSource& source : wanted) {
        if (source.label.empty()) {
            source.label = source.key.empty() ? fmt::format("Input {}", source.channel + 1) : source.key;
        }
        if (!audio::validStemKey(source.key) || std::find(taken.begin(), taken.end(), source.key) != taken.end()) {
            source.key = audio::makeStemKey(source.label, taken);
        }
        taken.push_back(source.key);
    }
    if (wanted == inputSources_) {
        return;
    }
    // ADR-1582: only trims moved: no stream, tier or analysis changes; the analysis thread picks them up.
    if (wanted.size() == inputSources_.size() && channels_ && channels_->size() == wanted.size()) {
        bool trimsOnly = true;
        for (std::size_t i = 0; i < wanted.size(); ++i) {
            audio::InputSource a = wanted[i];
            a.gainDb = inputSources_[i].gainDb;
            trimsOnly = trimsOnly && a == inputSources_[i];
        }
        if (trimsOnly) {
            for (std::size_t i = 0; i < wanted.size(); ++i) {
                channels_->setGainDb(i, wanted[i].gainDb);
            }
            inputSources_ = std::move(wanted);
            return;
        }
    }
    for (const signals::StemSignals& old : inputSignals_) {
        old.publishInactive(bus_); // a key gone, or class names a source no longer a drums source has (ADR-1630)
    }
    std::vector<std::string> previousKeys;
    for (const signals::StemSignals& old : inputSignals_) {
        previousKeys.push_back(old.key);
    }
    inputSources_ = std::move(wanted);
    inputSignals_.clear();
    for (const audio::InputSource& source : inputSources_) {
        inputSignals_.push_back(signals::StemSignals::declare(bus_, source.key, source.label, source.role));
        declareRole(source.role); // ADR-1630
    }
#if defined(__APPLE__)
    // The capture path follows whether there are sources (ADR-1522): reopen the same device on the other one.
    const bool plainPath = input_ && input_->deviceId().empty();
    const bool synthetic = input_ && input_->deviceId().starts_with("synthetic:");
    if (input_ && !synthetic && plainPath == wantsMultichannelPath()) {
        const std::string selector = inputSelector_;
        if (auto r = useAudioInput(selector); !r) {
            log::warn("audio input: reopening '{}' for its sources: {}", selector, r.error().message);
            noteBindingProblem("audio input: " + r.error().message);
        }
        rebind();
        return;
    }
#endif
    if (input_) {
        if (channels_) {
            channels_->stop(); // before the input replaces the streams it reads; the rebuild adopts what is unchanged
        }
        input_->setSources(inputSources_);
        rebuildChannelAnalysis(previousKeys);
    } else {
        inputLatches_.assign(inputSources_.size(), {});
        inputLastFrame_.assign(inputSources_.size(), {});
        inputActive_.assign(inputSources_.size(), 0);
    }
    publishRoles(bus_); // ADR-1630
    rebind();
}

void Engine::setInputMainChannels(std::vector<std::uint32_t> channels) {
    std::sort(channels.begin(), channels.end());
    channels.erase(std::unique(channels.begin(), channels.end()), channels.end());
    if (channels == inputMain_) {
        return;
    }
    inputMain_ = std::move(channels);
    if (!input_) {
        return;
    }
#if defined(__APPLE__)
    const bool plainPath = input_->deviceId().empty();
    if (!input_->deviceId().starts_with("synthetic:") && plainPath == wantsMultichannelPath()) {
        if (auto r = useAudioInput(inputSelector_); !r) {
            noteBindingProblem("audio input: " + r.error().message);
        }
        return;
    }
#endif
    if (channels_) {
        channels_->stop();
    }
    input_->setMainChannels(inputMain_);
    std::vector<std::string> keys;
    for (const signals::StemSignals& s : inputSignals_) {
        keys.push_back(s.key);
    }
    rebuildChannelAnalysis(keys);
}

void Engine::rebuildChannelAnalysis(const std::vector<std::string>& previousKeys) {
    // The render side's state per source follows its key, so an edit to one source leaves the others' latches alone.
    std::vector<analysis::LiveStemLatch> latches(inputSources_.size());
    std::vector<std::int64_t> last(inputSources_.size());
    std::vector<std::uint8_t> active(inputSources_.size(), 0);
    for (std::size_t i = 0; i < inputSources_.size(); ++i) {
        for (std::size_t j = 0; j < previousKeys.size() && j < inputLatches_.size(); ++j) {
            if (previousKeys[j] == inputSources_[i].key && j < inputLastFrame_.size() && j < inputActive_.size()) {
                latches[i] = inputLatches_[j];
                last[i] = inputLastFrame_[j];
                active[i] = inputActive_[j];
            }
        }
    }
    inputLatches_ = std::move(latches);
    inputLastFrame_ = std::move(last);
    inputActive_ = std::move(active);
    liveFeeds_.reset(); // it reads `channels_`
    std::unique_ptr<analysis::ChannelAnalysis> previous = std::move(channels_);
    if (!input_ || inputSources_.empty()) {
        return; // `previous` goes, stopping its thread
    }
    std::vector<analysis::ChannelAnalysis::Source> sources;
    for (std::size_t i = 0; i < inputSources_.size(); ++i) {
        const audio::InputSource& s = inputSources_[i];
        const bool fed = fedForResponse(feeds_, s.key, s.role); // ADR-1580: needs the hits tier
        sources.push_back({.stream = input_->sourceStream(i),
                           .pair = s.pair,
                           .hits = fed,
                           .gainDb = s.gainDb,
                           .feed = fed});
    }
    channels_ = std::make_unique<analysis::ChannelAnalysis>(std::move(sources), input_->sampleRate(), analyzerConfig_,
                                                            std::move(previous));
    // ADR-1580: the live response feeds, routed by key onto these sources.
    if (feeds_.anyResponse()) {
        std::vector<std::size_t> slots;
        analysis::FeedRouting routing;
        const auto route = [&](const std::string& key) -> int {
            const int i = liveSourceIndex(key);
            if (i < 0) {
                return -1; // not a live source: the mix (the offline warning names it)
            }
            const auto it = std::find(slots.begin(), slots.end(), static_cast<std::size_t>(i));
            if (it != slots.end()) {
                return static_cast<int>(it - slots.begin());
            }
            slots.push_back(static_cast<std::size_t>(i));
            return static_cast<int>(slots.size()) - 1;
        };
        for (std::size_t k = 0; k < routing.hit.size(); ++k) {
            const std::string& key = feeds_.hitSource(k);
            routing.hit[k] = audio::feedIsContact(key) ? feedElsewhere(k) : route(key);
        }
        routing.levels = route(feeds_.levels);
        if (routing.any()) {
            liveFeeds_ = std::make_unique<analysis::LiveFeedMixer>(*channels_, std::move(slots), routing);
        }
    }
    if (takeRun_ == nullptr) {
        channels_->start(); // a take steps it (ADR-3338)
    }
}

void Engine::watchInputDevice() {
    // ADR-2885: the system's default output or input changed; reopen on our own thread (miniaudio no longer does it on
    // Core Audio's).
    if (player_) {
        player_->followDefaultOutput();
    }
    if (input_) {
        input_->followDefaultInput();
    }
    // ADR-1522: the Core Audio backend's device went away or changed format. Nothing else is opened in its place
    // (the brief: never a silent substitute); the same device is reopened when it is back, checked once a second.
    if (!input_ || input_->deviceId().empty() || input_->deviceId().starts_with("synthetic:")) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    const bool changed = input_->formatChanged();
    if (input_->connected() && !changed) {
        return;
    }
    if (!input_->connected() && !inputStopped_) {
        // The device has gone: stop its IO now (AUHAL keeps calling back against another device otherwise).
        input_->stopCapture();
        inputStopped_ = true;
        log::warn("audio input '{}' disconnected; waiting for it to come back", input_->deviceName());
    }
    if (!changed && now - inputRetry_ < std::chrono::seconds(1)) {
        return;
    }
    inputRetry_ = now;
    const std::string uid = input_->deviceId();
    if (!audio::coreAudioDevicePresent(uid)) {
        return; // still gone: its sources read inactive, the panel says disconnected
    }
    log::info("audio input '{}': {}; reopening", input_->deviceName(), changed ? "its format changed" : "it is back");
    if (auto r = useAudioInputBackend(std::make_unique<audio::CoreAudioCapture>(uid)); !r) {
        log::warn("audio input: reopening '{}': {}", uid, r.error().message);
    }
}

Engine::InputLatency Engine::inputLatency() const {
    InputLatency out;
    std::vector<double> v = inputLatencyMs_;
    out.events = v.size();
    if (v.empty()) {
        return out;
    }
    std::sort(v.begin(), v.end());
    out.p50Ms = v[v.size() / 2];
    out.p99Ms = v[std::min(v.size() - 1, v.size() * 99 / 100)];
    out.maxMs = v.back();
    return out;
}

// Once every ten seconds while live sources run: what they cost and how they are doing, in the log (the benchmark
// reads it; a performer's session log keeps it).
void Engine::reportInputSources() {
    if (!input_ || !channels_ || inputSources_.empty()) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (inputReportAt_ == std::chrono::steady_clock::time_point{}) {
        inputReportAt_ = now;
        inputReportBusy_ = channels_->busyMicros();
        return;
    }
    const double wall = std::chrono::duration<double, std::micro>(now - inputReportAt_).count();
    if (wall < 10e6) {
        return;
    }
    const double busy = channels_->busyMicros();
    const auto st = input_->stats();
    const InputLatency lat = inputLatency();
    std::size_t active = 0;
    for (const std::uint8_t a : inputActive_) {
        active += a;
    }
    log::info("live input sources: {} of {} active; callback {:.2f} us mean, {:.1f} us max; drops {} gaps {} "
              "overloads {}; analysis {:.1f} us per source-hop, pass max {:.0f} us, {:.2f}% of a core; onset latency "
              "p50 {:.1f} ms p99 {:.1f} ms max {:.1f} ms over {} events",
              active, inputSources_.size(), st.callbackMeanMicros, st.callbackMaxMicros, st.droppedBlocks, st.gaps,
              st.overloads, channels_->hopMicros(), channels_->passMaxMicros(), 100.0 * (busy - inputReportBusy_) / wall,
              lat.p50Ms, lat.p99Ms, lat.maxMs, lat.events);
    inputReportAt_ = now;
    inputReportBusy_ = busy;
}

std::int64_t Engine::sourceClockNs() const {
    return takeRun_ != nullptr ? takeRun_->nanos
                               : std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count();
}

void Engine::publishInputSources() {
    // A source with no frame for this long reads inactive: the device stalled, or its analysis cannot keep up. Never
    // a held value, never an event that stays asserted.
    constexpr std::int64_t kStale = 250'000'000; // ns
    const std::int64_t now = sourceClockNs();
    const bool live = input_ && input_->connected();
    const int historySpectrum = liveSourceIndex(feeds_.spectrumSource()); // ADR-1631
    const int historyOnsets = liveSourceIndex(feeds_.onsetsSource());
    for (std::size_t i = 0; i < inputSignals_.size(); ++i) {
        const signals::StemSignals& ids = inputSignals_[i];
        if (live && channels_ && i < channels_->size() && channels_->acquire(i)) {
            analysis::LiveStemFrame f = channels_->latest(i);
            inputLatches_[i].apply(f);
            ids.publish(bus_, f.frame);
            if (static_cast<int>(i) == historySpectrum) {
                liveHistoryRow_ = f.frame.spectrumRow; // ADR-1631
            }
            if (static_cast<int>(i) == historyOnsets) {
                const std::array<float, 3> rows = analysis::sourceOnsetRows(f.frame);
                for (std::size_t k = 0; k < rows.size(); ++k) {
                    liveHistoryPending_[k] = std::max(liveHistoryPending_[k], rows[k]); // until the next history row
                }
            }
            if (takeRun_ == nullptr && f.frame.onset && input_->sampleRate() > 0) { // latency measures the machine
                // When the newest sample of the window that found it arrived, from the input's last block stamp.
                const audio::AudioInput::BlockStamp stamp = input_->lastBlock();
                const double rate = static_cast<double>(input_->sampleRate());
                const double windowEnd = f.frame.timeSeconds * rate + static_cast<double>(analyzerConfig_.windowSize) / 2.0;
                const double arrivedNs = static_cast<double>(stamp.steadyNs) -
                                         (static_cast<double>(stamp.frameEnd) - windowEnd) / rate * 1e9;
                const auto nowNs = static_cast<double>(now);
                constexpr std::size_t kLatencyRing = 1024;
                if (inputLatencyMs_.size() < kLatencyRing) {
                    inputLatencyMs_.push_back((nowNs - arrivedNs) / 1e6);
                } else {
                    inputLatencyMs_[inputLatencyNext_] = (nowNs - arrivedNs) / 1e6;
                    inputLatencyNext_ = (inputLatencyNext_ + 1) % kLatencyRing;
                }
            }
            inputLastFrame_[i] = now;
            inputActive_[i] = 1;
        } else if (live && inputActive_[i] != 0 && now - inputLastFrame_[i] <= kStale) {
            ids.clearEvents(bus_); // no new hop this frame: keep the levels, drop the pulses
        } else {
            ids.publishInactive(bus_);
            inputActive_[i] = 0;
        }
    }
}

FrameTime Engine::tick(FrameClock& clock) {
    FrameTime time = clock.tick();
    if (mode_ == EngineMode::Offline) {
        // Nothing to decide: the fixed-step clock is the authority offline. `update` is what records
        // the position on the transport, because an offline caller may build its own `FrameTime` and
        // call `update` without ever coming through here -- the render job does not, but several
        // tests and the headless benchmark do, and a timeline that only advanced for callers who
        // used the right entry point would be a trap.
        lastRenderTime_ = time.renderTime;
        return time;
    }
    transport_.setMode(TransportMode::Realtime);
    refreshTransport();
    if (timePolicy_ == TimePolicy::Stepped || (timePolicy_ == TimePolicy::StoppedFrozen && !transport_.isPlaying())) {
        // ADR-2154: the clock is held. The wall clock is re-anchored at the held time every tick, so a
        // policy change back to StoppedAmbient (or a play) resumes from here rather than jumping by the
        // time spent frozen. Stepped holds even a playing transport: only a step moves it.
        time.renderTime = lastRenderTime_;
        time.deltaTime = 0.0;
        clock.seek(lastRenderTime_);
        return time;
    }
    if (transport_.isPlaying()) {
        // Audio is still the master clock while it is running (ADR-012): the transport reads the
        // play-head rather than integrating, so a device that jitters or stalls cannot make the
        // visuals drift away from the sound. With no audio -- or at any rate but 1x, where the
        // device is deliberately silent -- it integrates the elapsed wall time instead, which is the
        // case that did not exist before and is the whole point of this class.
        const bool follow = audioFollowing_ && player_ && player_->isPlaying();
        const TransportTick tick = follow ? transport_.follow(player_->positionSeconds())
                                          : transport_.advance(time.deltaTime);
        if (tick.looped) {
            // A wrap is a discontinuity like any seek, and everything a seek resynchronises has to
            // be resynchronised here too -- the entities, the event scheduler, the cue state, the
            // music classifier -- or the second lap is not the first lap.
            seekSeconds(tick.positionSeconds);
        } else if (tick.reachedEnd) {
            static_cast<void>(syncAudioToTransport(false)); // the piece is over; the device stops with it
        }
        time.renderTime = transport_.positionSeconds();
        clock.seek(time.renderTime);
    }
    lastRenderTime_ = time.renderTime;
    return time;
}

// ---- the time policy (ADR-2154) ----------------------------------------------------------------------

const char* timePolicyName(TimePolicy policy) {
    switch (policy) {
    case TimePolicy::Running: return "running";
    case TimePolicy::StoppedFrozen: return "stopped-frozen";
    case TimePolicy::StoppedAmbient: return "stopped-ambient";
    case TimePolicy::Stepped: return "stepped";
    case TimePolicy::Offline: return "offline";
    }
    return "stopped-ambient";
}

std::optional<TimePolicy> parseTimePolicy(std::string_view name) {
    for (const TimePolicy p : {TimePolicy::Running, TimePolicy::StoppedFrozen, TimePolicy::StoppedAmbient,
                               TimePolicy::Stepped, TimePolicy::Offline}) {
        if (name == timePolicyName(p)) {
            return p;
        }
    }
    return std::nullopt;
}

TimePolicy Engine::effectiveTimePolicy() const {
    if (mode_ == EngineMode::Live && transport_.isPlaying() &&
        (timePolicy_ == TimePolicy::StoppedAmbient || timePolicy_ == TimePolicy::StoppedFrozen)) {
        return TimePolicy::Running;
    }
    return timePolicy_;
}

Result<void> Engine::setTimePolicy(TimePolicy policy) {
    if (policy == TimePolicy::Running) {
        return fail("'running' is what a playing transport is, not a setting: play the transport");
    }
    if ((policy == TimePolicy::Offline) != (mode_ == EngineMode::Offline) && policy != TimePolicy::Stepped) {
        return fail("'{}' is not a policy a {} engine can follow", timePolicyName(policy),
                    mode_ == EngineMode::Offline ? "offline" : "live");
    }
    if (policy != timePolicy_) {
        log::info("time policy: {} -> {}", timePolicyName(timePolicy_), timePolicyName(policy));
    }
    timePolicy_ = policy;
    return {};
}

void Engine::settle() {
    if (timePolicy_ != TimePolicy::Stepped && timePolicy_ != TimePolicy::Offline) {
        return;
    }
    if (settledOnce_ && settledRevision_ == revisions_.project && settledFrame_ == steppedFrame_) {
        return;
    }
    FrameTime time{};
    time.renderTime = lastRenderTime_;
    time.deltaTime = 0.0;
    time.frameIndex = steppedFrame_;
    update(time);
    settledOnce_ = true;
    settledRevision_ = revisions_.project;
    settledFrame_ = steppedFrame_;
}

Result<FrameTime> Engine::stepFrames(int frames, double fps) {
    if (timePolicy_ != TimePolicy::Stepped) {
        return fail("stepping needs the stepped time policy, and this engine's is '{}'", timePolicyName(timePolicy_));
    }
    if (frames < 1 || !(fps > 0.0)) {
        return fail("a step is at least one frame at a positive frame rate");
    }
    const double dt = 1.0 / fps;
    const double base = lastRenderTime_;
    FrameTime time{};
    for (int i = 1; i <= frames; ++i) {
        time.renderTime = base + static_cast<double>(i) * dt; // from the base, so n steps are exactly n/fps
        time.deltaTime = dt;
        time.frameIndex = ++steppedFrame_;
        if (mode_ == EngineMode::Live) {
            // Playing, as `tick` plays: the transport advances by the same step, and a wrap is a seek.
            transport_.setMode(TransportMode::Realtime);
            refreshTransport();
            if (transport_.isPlaying()) {
                const TransportTick tick = transport_.advance(dt);
                if (tick.looped) {
                    seekSeconds(tick.positionSeconds);
                }
            }
        }
        lastRenderTime_ = time.renderTime;
        update(time);
    }
    // ADR-2179: the stepped frame is current; a read after it must not re-evaluate it (and lose its events).
    settledOnce_ = true;
    settledRevision_ = revisions_.project;
    settledFrame_ = steppedFrame_;
    return time;
}

void Engine::publishFrame(SignalClock& clock, signals::SignalBus& bus, const analysis::AnalysisFrame& frame) const {
    clock.latest = frame;
    // ADR-1060: an event the runner carried onto several frames fires once.
    liveLatch_.apply(clock.latest);
    // ADR-896/898: live playback of a loaded file takes the whole-track analysis's beat and band
    // onsets at the same position, so the editor hears what a render of the same second hears. Live
    // INPUT has no track and keeps the causal tracker's answers.
    if (track_ != nullptr && input_ == nullptr && !track_->empty()) {
        clock.liveOverlaySeconds = analysis::overlayTrackFields(clock.latest, *track_, clock.liveOverlaySeconds);
    }
    const analysis::AnalysisFrame& published = clock.latest;
    clock.hasFrame = true;
    audioSignals_.publish(bus, published);
    // Live, this is every analysis frame the render thread sees. Offline it is the last of the
    // batch update() already walked, which consume() recognises by frame index and ignores.
    // ADR-1581: music.* takes its beat from the clock's grid when that is a stem's (playback of a file: the track
    // frame at this instant) or a live source's.
    std::optional<MusicRuntime::BeatFields> gridBeat;
    if (liveTempo()) {
        gridBeat = MusicRuntime::BeatFields{}; // ADR-3359: the metre's events come from the live beat clock
    } else if (input_ == nullptr && !gridBeatCount_.empty() && track_ != nullptr && !track_->empty()) {
        const analysis::AnalysisFrame& here = track_->at(published.timeSeconds);
        gridBeat = gridBeatAt(static_cast<std::size_t>(&here - track_->frames().data()));
    }
    clock.music.consume(published, meter(), gridBeat);
}

bool Engine::consumeAnalysis(SignalClock& clock, signals::SignalBus& bus, double renderTime) const {
    if (!track_ || track_->empty()) {
        audioSignals_.publishSilence(bus);
        return false;
    }
    // Consume every analysis frame whose centre lies at or before renderTime so events that fall
    // between two render frames are not lost at low frame rates: the broadband onset (with the
    // register of the strongest) and the tracked beat are each OR-ed across the batch. Before that
    // only the onset was, and `audio.beat` lost about a third of its beats at 60 fps (a beat on any
    // but the batch's last analysis frame).
    const auto& frames = track_->frames();
    const analysis::Meter m = meter();
    bool onset = false;
    float onsetStrength = 0.0f;
    std::array<float, 3> onsetRegister{};
    bool beat = false;
    std::size_t cursor = clock.analysisCursor;
    while (cursor < frames.size() && frames[cursor].timeSeconds <= renderTime) {
        const analysis::AnalysisFrame& f = frames[cursor];
        if (f.onset && (!onset || f.onsetStrength > onsetStrength)) {
            onset = true;
            onsetStrength = f.onsetStrength;
            onsetRegister = f.onsetRegister;
        }
        beat = beat || f.beat;
        // The classifier is fed here rather than from publishFrame() below, which only ever
        // sees the last frame of the batch: at 30 fps that is one analysis frame in three, and
        // a detector that samples the music at the frame rate is a detector whose answers
        // depend on the frame rate (ADR-073).
        clock.music.consume(f, m, gridBeatAt(cursor)); // ADR-1581: the beat from the clock's grid
        ++cursor;
    }
    if (cursor > clock.analysisCursor) {
        // Assigned rather than copied into a temporary, so a replay's thousands of frames reuse the
        // spectrum's capacity instead of allocating it each time (ADR-870).
        clock.latest = frames[cursor - 1];
        clock.latest.onset = onset;
        if (onset) {
            clock.latest.onsetStrength = onsetStrength;
            clock.latest.onsetRegister = onsetRegister;
        }
        clock.latest.beat = beat;
        clock.hasFrame = true;
        audioSignals_.publish(bus, clock.latest);
        clock.music.consume(clock.latest, m); // a repeat: ignored by index
        clock.analysisCursor = cursor;
        return true;
    }
    if (clock.hasFrame) {
        // No new analysis this render frame: keep continuous values, drop the event pulses.
        audioSignals_.clearEvents(bus);
    } else {
        audioSignals_.publishSilence(bus);
    }
    return false;
}

bool Engine::advanceClock(SignalClock& clock, signals::SignalBus& bus, const FrameTime& time,
                          bool newAnalysisFrame, const ClockInputs& in) const {
    const double bpm = in.bpm;
    // ADR-896: the one meter, resolved once for the frame, that every count below is divided by.
    const analysis::Meter m = meter();
    bool pulse = false;
    bool running = true;
    double clockBeats = 0.0;
    float source = 0.0f; // ADR-1724
    double publishedBpm = bpm;
    // An analysed grid is the clock whenever there is one and nothing else owns the beat: a file is
    // loaded (not live input) and no MIDI clock is running. In both engine modes, so the editor's
    // bars are the render's bars.
    // ADR-1581: the mix's grid, or the beat feed's stem's (`grid_`).
    const std::vector<double>* grid =
        !in.live && !in.midi && input_ == nullptr && !grid_.empty() ? &grid_.beats.beatTimes : nullptr;
    if (in.live) {
        // ADR-3359: one clock, its own position. The analyser's beat is not read.
        pulse = control::advanceLiveBeat(clock.live, in.liveBeat);
        clockBeats = clock.live.position;
        clock.beatPhase = clockBeats - std::floor(clockBeats);
        clock.beatCount = static_cast<std::uint32_t>(clockBeats);
        source = clock.live.fromClock ? 1.0f : 3.0f;
        publishedBpm = clock.live.shownBpm;
    } else if (in.midi) {
        // The MIDI clock owns the beat clock: phase and count come straight from the tracker
        // (already extrapolated to this frame by the hub). Its beat 0 is the song's first beat.
        clock.beatPhase = in.midiPhase;
        clock.beatCount = in.midiCount;
        pulse = in.midiPulse;
        clockBeats = static_cast<double>(in.midiCount) + in.midiPhase;
        source = 1.0f;
    } else if (grid != nullptr) {
        // ADR-896: a pure function of the second -- interpolated between tracked beats, extrapolated
        // at the track's tempo outside them -- so a seek lands on the beat a play reaches, at any
        // frame rate. The pulse is the frame on which the clock passes a whole beat.
        clockBeats = analysis::clockBeatsAt(*grid, grid_.beatSeconds(), time.renderTime);
        pulse = clock.haveClockBeats && std::floor(clockBeats) > std::floor(clock.clockBeats);
        clock.beatPhase = clockBeats - std::floor(clockBeats);
        source = grid_.manual ? 4.0f : 2.0f; // ADR-1783
        // ADR-1782: the grid's own tempo here (it follows a tempo change), not the whole file's.
        if (const double local = analysis::localBpmAt(*grid, time.renderTime); local > 0.0) {
            publishedBpm = local;
        }
    } else if (bpm > 0.0) {
        source = 3.0f;
        // No grid: advance the per-frame beat clock at the tempo, re-synced to the song's frames when they
        // carry beats.
        clock.beatPhase += time.deltaTime * bpm / 60.0;
        if (newAnalysisFrame && clock.latest.beatCount != clock.lastAnalysisBeatCount) {
            clock.beatPhase = static_cast<double>(clock.latest.beatPhase);
            clock.beatCount = clock.latest.beatCount;
            clock.lastAnalysisBeatCount = clock.latest.beatCount;
            pulse = true;
        } else if (clock.beatPhase >= 1.0) {
            clock.beatPhase -= 1.0;
            ++clock.beatCount;
            pulse = true;
        }
        // Resynchronised to a tracker, `beatCount` counts the beats that have landed, so the beat
        // this frame is in is one less. Free-running from the first frame with no tracked beat yet
        // (a tempo with no audio), the count started at 0 on the first beat and already is it.
        const double landed = clock.lastAnalysisBeatCount > 0 ? 1.0 : 0.0;
        clockBeats = static_cast<double>(clock.beatCount) - landed + clock.beatPhase;
    } else {
        clock.beatPhase = 0.0;
        running = false;
    }
    clock.clockBeats = clockBeats;
    clock.haveClockBeats = running;
    // The musical position: 0.0 on beat 1 of bar 1. With no clock at all everything sits at zero.
    const double musical = running ? m.beats(clockBeats) : 0.0;

    const double duration = in.duration;
    bus.set(timeSignals_.seconds, static_cast<float>(time.renderTime));
    bus.set(timeSignals_.progress, duration > 0.0 ? static_cast<float>(std::clamp(in.position / duration, 0.0, 1.0)) : 0.0f);
    bus.set(timeSignals_.playing, in.playing ? 1.0f : 0.0f);
    bus.set(timeSignals_.beatPhase, static_cast<float>(clock.beatPhase));
    bus.setEvent(timeSignals_.beatPulse, pulse, 1.0f);
    if (timeSignals_.clockSource != signals::kInvalidSignal) {
        bus.set(timeSignals_.clockSource, source); // ADR-1724
    }
    bus.set(timeSignals_.beatCount, static_cast<float>(std::floor(musical)));
    bus.set(timeSignals_.bpm, static_cast<float>(publishedBpm));
    bus.set(timeSignals_.barPhase, static_cast<float>(m.barPhase(musical)));
    {
        // Phrases and sections from the beat clock: continuous phases plus an event at each phrase
        // boundary, so a state machine can escalate over musical structure rather than per beat.
        const double phrases = musical / static_cast<double>(m.beatsPerPhrase());
        const double sections = musical / static_cast<double>(m.beatsPerSection());
        const auto phraseIndex = static_cast<std::int64_t>(std::floor(phrases));
        bus.set(timeSignals_.phrasePhase, static_cast<float>(phrases - std::floor(phrases)));
        bus.set(timeSignals_.phraseCount, static_cast<float>(phraseIndex));
        bus.setEvent(timeSignals_.phrasePulse,
                     clock.lastPhraseIndex != SignalClock::kNoIndex && phraseIndex != clock.lastPhraseIndex, 1.0f);
        clock.lastPhraseIndex = phraseIndex;
        bus.set(timeSignals_.sectionPhase, static_cast<float>(sections - std::floor(sections)));
        bus.set(timeSignals_.sectionCount, static_cast<float>(std::floor(sections)));
    }
    {
        // ADR-899: the authored section timeline -- which section the transport is in, how far
        // through it, the energy its author (or the analysis) gave it, and an event on the frame it
        // changes. A function of the position, so a replay rebuilds it exactly.
        const song::SectionTimeline& timeline = sequence_.sectionTimeline;
        std::int64_t index = -1;
        float progress = 0.0f;
        float energy = 0.0f;
        if (const auto found = timeline.indexAt(in.position)) {
            const song::Section& section = timeline.sections[*found];
            index = static_cast<std::int64_t>(*found);
            const double span = section.endSeconds - section.startSeconds;
            progress = span > 0.0 ? static_cast<float>(std::clamp((in.position - section.startSeconds) / span, 0.0, 1.0))
                                  : 0.0f;
            energy = section.energy;
        }
        bus.set(timeSignals_.timelineSection, static_cast<float>(index));
        bus.set(timeSignals_.timelineProgress, progress);
        bus.set(timeSignals_.timelineEnergy, energy);
        bus.setEvent(timeSignals_.timelineChange,
                     clock.lastSectionIndex != SignalClock::kNoIndex && index != clock.lastSectionIndex, 1.0f);
        clock.lastSectionIndex = index;
    }
    if (in.live) {
        // ADR-3359: what would have carried a detected beat carries the clock's.
        analysis::AnalysisFrame& f = clock.latest;
        f.beat = pulse;
        f.tempoBpm = static_cast<float>(publishedBpm);
        f.tempoConfidence = 1.0f;
        f.beatPhase = static_cast<float>(clock.beatPhase);
        f.beatCount = clock.beatCount + 1; // beats that have landed
        audioSignals_.publishBeat(bus, f);
        clock.music.liveBeat(pulse, m, clockBeats, time.renderTime);
    }
    // The classifier's events, after the clock as they always were. Unconditional: no audio
    // consumed means every music.* signal is false.
    clock.music.publish(bus);
    // ADR-1020: the Sonic Character walks the analysis frames up to this instant (the hop clock, like the
    // classifier), and the musical context is read at it. No setup: zeros, and no work.
    // ADR-1025: while live input runs, the live session publishes these instead (after this, on the engine's own
    // bus); a replay bus then carries nothing sonic, like any other live-only signal.
    if (!liveSonic_.running()) {
        clock.sonic.setControls(responseControls_); // ADR-1062: the performer's controls, the same on a replay
        if (sonic_ && track_ != nullptr && !track_->empty()) {
            clock.sonic.advance(*sonic_, *track_, time.renderTime);
        }
        clock.sonic.publish(sonic_.get(), bus, time.renderTime);
    }
    return pulse;
}

void Engine::updateTimeSignals(const FrameTime& time, bool newAnalysisFrame) {
    syncResponseControls(); // ADR-1062: before the clock steps the response model
    const auto& midiClock = controlHub_.midiClock();
    const bool live = liveTempo();
    // ADR-3359: live, a clock that is there is followed; a file keeps to what the project asked for.
    midiClockActive_ = live ? midiClock.present()
                            : tempoSource_ == TempoSource::MidiClock && midiClock.running() && midiClock.hasTempo();
    // The same resolution the transport readout uses, so the picture and the display cannot be
    // driven by different numbers (ADR-394). The *phase* still comes from the analyzer even
    // when the bpm came from a tag, because a BPM tag has no phase in it.
    ClockInputs in;
    in.bpm = resolvedTempo().second;
    if (live) {
        in.live = true;
        in.liveBeat = {.dt = time.deltaTime,
                       .transportBpm = tempoOverride_.available ? tempoOverride_.bpm : kDefaultLiveBpm,
                       .clockPresent = midiClock.present(),
                       .clockBpm = midiClock.bpm(),
                       .clockShownBpm = midiClock.shownBpm(),
                       .clockPlaced = midiClock.placed(),
                       .clockPosition = midiClock.position(),
                       .relocations = midiClock.relocations(),
                       .sinceTickSeconds = midiClock.sinceTickSeconds()};
        const analysis::Meter m = meter();
        in.liveBeat.mark = pendingBeatMark_;
        in.liveBeat.downbeat = m.downbeat;
        in.liveBeat.beatsPerBar = m.beatsPerBar;
        if (pendingBeatMark_ >= 0 && takeRecorder_ != nullptr) {
            takeRecorder_->beatMark(pendingBeatMark_);
        }
    } else if (midiClockActive_) {
        in.midi = true;
        in.bpm = midiClock.bpm();
        in.midiPhase = midiClock.beatPhase();
        in.midiCount = midiClock.beatCount();
        in.midiPulse = midiClock.beatEvent();
    }
    in.position = positionSeconds();
    in.duration = durationSeconds();
    in.playing = isPlaying();
    pendingBeatMark_ = -1;
    const bool pulse = advanceClock(clock_, bus_, time, newAnalysisFrame, in);
    if (liveSonic_.running()) {
        liveSonic_.setControls(responseControls_);
        liveSonic_.frame(*activeSonicSetup(), liveTimbre_.get(), bus_, liveFrameSeconds_, liveFrameNs_,
                         input_ != nullptr ? liveFeeds_.get() : nullptr); // ADR-1580
    }

    sourceContext_.time = time;
    sourceContext_.audioPosition = in.position;
    sourceContext_.audioDuration = in.duration;
    sourceContext_.playing = in.playing;
    sourceContext_.beatPhase = static_cast<float>(clock_.beatPhase);
    sourceContext_.musicalBeats = clock_.haveClockBeats ? meter().beats(clock_.clockBeats) : 0.0;
    sourceContext_.tempoBpm = static_cast<float>(live ? clock_.live.shownBpm : in.bpm);
    sourceContext_.beatEvent = pulse;
}

void Engine::reportCuePresetOverrides() {
    // A cue recalls its preset into the base values the moment the playhead reaches it, so a value
    // the scene file authored and a value a cue preset names are not in competition: the preset
    // wins, from that cue onward. That precedence is right -- a cue arc is a deliberate statement
    // about time and a scene file is the starting condition -- and it was silent, which is not.
    // Hyperspace's gate plates went through a dozen material edits that did exactly nothing
    // because a preset was pinning their emission (docs/shot-hyperspace.md).
    //
    // Measured once, here, against the values in effect at load, which is exactly the question an
    // author is asking when they edit a scene file and re-run. Deduplicated across cues and
    // reported as one line, because *every* cue preset overrides something -- that is what a cue
    // is -- and a notice per cue would be a notice nobody reads. This is not a load fault, so it
    // does not go in projectWarnings(); `cuePresetOverrides()` is where the inspector reads it.
    cuePresetOverrides_.clear();
    if (!timeline_.enabled || timeline_.cues().empty()) {
        return;
    }
    std::set<std::string> paths;
    std::size_t cues = 0;
    for (const auto& cue : timeline_.cues()) {
        if (cue.preset.empty()) {
            continue;
        }
        const auto* preset = presets_.find(cue.preset);
        if (preset == nullptr) {
            continue; // applyCues() warns about this when it gets there
        }
        const auto conflicts = params::presetConflicts(params_, *preset);
        if (conflicts.empty()) {
            continue;
        }
        ++cues;
        for (const auto& conflict : conflicts) {
            paths.insert(conflict.path);
        }
    }
    if (paths.empty()) {
        return;
    }
    cuePresetOverrides_.assign(paths.begin(), paths.end());
    constexpr std::size_t kListed = 10;
    std::string listed;
    for (std::size_t i = 0; i < cuePresetOverrides_.size() && i < kListed; ++i) {
        listed += (i == 0 ? "" : ", ") + cuePresetOverrides_[i];
    }
    if (cuePresetOverrides_.size() > kListed) {
        listed += fmt::format(", and {} more", cuePresetOverrides_.size() - kListed);
    }
    log::warn("{} cue preset(s) take over {} value(s) the scene set; editing these in the scene "
              "file will not survive the first cue that names them: {}",
              cues, cuePresetOverrides_.size(), listed);
}

void Engine::setViewport(std::uint32_t width, std::uint32_t height) {
    viewportWidth_ = width;
    viewportHeight_ = height;
}

void Engine::updateTimelineClock(const FrameTime& time) {
    // The transport, unconditionally. This line used to read
    //
    //     timelineClock_.seconds = audioFile_ ? positionSeconds() : time.renderTime;
    //
    // and that ternary was the defect (ADR-102): with no audio file the timeline followed the
    // free-running render clock, so a project without audio could not be paused or seeked -- any
    // seek was overwritten on the very next frame -- and one with audio was bounded by the length of
    // the wav however long the sequence was.
    static_cast<void>(time);
    timelineClock_.seconds = transport_.positionSeconds();
    // ADR-896: the musical position, so a key at beat 0 lands on beat 1 of bar 1 and one at beat 4
    // on bar 2 -- the same numbering the bus, the LFOs and the triggers use.
    timelineClock_.beats = sourceContext_.musicalBeats;
}

void Engine::applyCues() {
    if (!timeline_.enabled) {
        return;
    }
    const auto state = timeline_.cueAt(timelineClock_);
    if (state.index != cueState_.index) {
        // A new cue took effect (forward playback, a seek, or an edit): remember where the
        // morph starts from and apply the preset from scratch.
        cueFrom_ = params::capturePreset(params_, "cue-from");
        cueApplied_ = false;
    }
    cueState_ = state;
    if (state.index < 0 || cueApplied_) {
        return;
    }
    const auto& cues = timeline_.cues();
    if (static_cast<std::size_t>(state.index) >= cues.size()) {
        return;
    }
    const auto& cue = cues[static_cast<std::size_t>(state.index)];
    if (cue.preset.empty()) {
        cueApplied_ = true; // a marker only
        return;
    }
    const auto* preset = presets_.find(cue.preset);
    if (preset == nullptr) {
        log::warn("timeline cue '{}': preset '{}' not found", cue.name, cue.preset);
        cueApplied_ = true;
        return;
    }
    if (state.progress >= 1.0f) {
        runWrites_.write(params_, *preset, [&] { params::applyPreset(params_, *preset); });
        cueApplied_ = true;
    } else {
        runWrites_.write(params_, *preset, [&] { params::applyPresetBlend(params_, cueFrom_, *preset, state.progress); });
    }
}

namespace {

// Where the world's nodes are, for an effect resolving a `node:` or `owner` source (ADR-207/702). An interface
// rather than a lambda so resolution allocates nothing: the engine counts allocations per frame.
class CompositionEffectScene final : public world::EffectSceneQuery {
public:
    CompositionEffectScene(const scene::Composition* comp, const world::HistoryBank* history,
                           std::span<const world::EffectInstance> effects = {},
                           std::span<const std::uint32_t> order = {})
        : comp_(comp), history_(history), effects_(effects), order_(order) {}

    // The frame's context, for re-evaluating XFORM offsets at past instants. Set once the context
    // (which points back at this adapter) exists.
    void setContext(const world::EffectContext* ctx) { ctx_ = ctx; }

    [[nodiscard]] bool nodePosition(std::string_view name, glm::vec3& out) const override {
        if (comp_ == nullptr) {
            return false;
        }
        const scene::CompositionNode* node = comp_->findNode(std::string(name));
        if (node == nullptr) {
            return false;
        }
        out = comp_->nodeWorldTransform(*node).position;
        return true;
    }

    [[nodiscard]] bool nodeForward(std::string_view name, glm::vec3& out) const override {
        if (comp_ == nullptr) {
            return false;
        }
        const scene::CompositionNode* node = comp_->findNode(std::string(name));
        if (node == nullptr) {
            return false;
        }
        // The node's -Z axis, which is the convention the rest of the engine uses for "forward".
        out = comp_->nodeWorldTransform(*node).rotation * glm::vec3(0.0f, 0.0f, -1.0f);
        return true;
    }

    [[nodiscard]] bool nodeView(std::string_view name, world::NodeView& out) const override {
        return comp_ != nullptr && comp_->nodeView(name, out);
    }

    // ADR-703. From HIST: metres per second over the last simulation step (a backward difference of
    // the node's drawn position over 1/60 s, interpolated when a play's frames are not on that
    // grid). Deterministic under seek because the history is checkpointed and replayed (ADR-700).
    // False when the node is not subscribed -- the engine subscribes the entity owner of every
    // type in a Wave 1 bucket -- or has not been recorded yet.
    //
    // Wave 2: an owner an XFORM type offsets is differenced over its DRAWN path instead (the history
    // re-applied with the offset at each end), so an orbiting saucer's Space Warp stretches along the
    // orbit. Every other owner keeps HIST's own difference, bit for bit.
    [[nodiscard]] bool nodeVelocity(std::string_view name, glm::vec3& out) const override {
        if (history_ == nullptr) {
            return false;
        }
        if (ctx_ == nullptr || !world::hasTransformProducer(effects_, name)) {
            return history_->velocity(name, out);
        }
        const std::size_t ring = history_->find(name);
        if (ring >= history_->ringCount() || history_->sampleCount(ring) == 0) {
            return false;
        }
        const double t1 = history_->sample(ring, history_->sampleCount(ring) - 1).t;
        double t0 = t1 - world::HistoryBank::kGridStep;
        double dt = world::HistoryBank::kGridStep;
        // ADR-983: not across a placement, as HIST's own velocity.
        if (double since = t0; history_->placementStart(ring, since) && since > t0) {
            t0 = since;
            dt = t1 - t0;
            if (dt <= 1e-9) {
                out = glm::vec3(0.0f); // placed on this sample: at rest
                return true;
            }
        }
        glm::vec3 p0;
        glm::vec3 p1;
        if (!nodeDrawnPosition(name, t1, p1)) {
            return false;
        }
        if (!nodeDrawnPosition(name, t0, p0)) {
            out = glm::vec3(0.0f); // one sample: at rest, as HIST says
            return true;
        }
        out = (p1 - p0) / static_cast<float>(dt);
        return true;
    }

    // ADR-1662. A terrain node's feature polyline, for a PathWave: the points its terrain samples (the
    // water's flow follows the same ones) and where the node stands.
    [[nodiscard]] bool featurePath(std::string_view name, std::string_view feature, std::span<const glm::vec3>& points,
                                   glm::mat4& transform) const override {
        if (comp_ == nullptr) {
            return false;
        }
        const scene::CompositionNode* node = comp_->findNode(std::string(name));
        if (node == nullptr || node->kind != scene::NodeKind::Terrain) {
            return false;
        }
        for (const world::Feature& f : node->worldMap.features) {
            if (f.name == feature && f.samplePath().size() >= 2) {
                points = f.samplePath();
                transform = comp_->nodeWorldTransform(*node).matrix();
                return true;
            }
        }
        return false;
    }

    // ADR-983. Where the node's current placement begins in HIST: a wake reads its path no further back.
    [[nodiscard]] bool nodePlacedSince(std::string_view name, double& out) const override {
        return history_ != nullptr && history_->placementStart(name, out);
    }

    [[nodiscard]] bool nodeDrawnPosition(std::string_view name, double t, glm::vec3& out) const override {
        world::HistorySample s;
        if (history_ == nullptr || !history_->sampleAt(name, t, s)) {
            return false;
        }
        out = s.position;
        if (ctx_ == nullptr || !world::hasTransformProducer(effects_, name)) {
            return true;
        }
        world::EffectContext at = *ctx_;
        at.seconds = t;
        at.scene = nullptr; // a Geometry type never reads the drawn scene (rendering-architecture §3)
        world::TransformOffset offset;
        if (world::transformOffsetAt(effects_, order_, at, name, offset)) {
            out = world::drawnOrigin(offset, s.position, s.rotation, s.scale);
        }
        return true;
    }

    // Wave 3 (phase 2): a Light owner's light as the frame places it -- the authored light, carried
    // by the drawn transform of the node it rides (the flatten's own rule, composition.cpp).
    [[nodiscard]] bool lightView(std::string_view id, world::LightView& out) const override {
        if (comp_ == nullptr) {
            return false;
        }
        for (const scene::Composition::AuthoredLight& a : comp_->authoredLights()) {
            // The stored id when there is one (no allocation); the derived one otherwise.
            if (!(a.id.empty() ? scene::Composition::authoredLightId(a) == id : a.id == id)) {
                continue;
            }
            const scene::PunctualLight& l = a.light;
            out = world::LightView{};
            out.position = l.position;
            out.direction = glm::length(l.direction) > 1e-6f ? glm::normalize(l.direction) : glm::vec3(0.0f, -1.0f, 0.0f);
            if (!a.node.empty()) {
                const scene::CompositionNode* node = comp_->findNode(a.node);
                if (node == nullptr) {
                    return false;
                }
                const scene::Transform t = comp_->nodeDrawnWorldTransform(*node);
                out.position = t.position + t.rotation * (l.position * t.scale);
                const glm::vec3 d = t.rotation * out.direction;
                out.direction = glm::length(d) > 1e-6f ? glm::normalize(d) : out.direction;
            }
            out.color = l.color;
            out.intensity = l.enabled ? l.intensity : 0.0f;
            out.range = l.range;
            out.spot = l.type == scene::PunctualLight::Type::Spot;
            out.directional = l.type == scene::PunctualLight::Type::Directional;
            out.outerCone = out.spot ? l.outerConeAngle : 0.0f;
            out.innerCone = out.spot ? l.innerConeAngle : 0.0f;
            return true;
        }
        return false;
    }

private:
    const scene::Composition* comp_;
    const world::HistoryBank* history_;
    std::span<const world::EffectInstance> effects_;
    std::span<const std::uint32_t> order_;
    const world::EffectContext* ctx_ = nullptr;
};

// ADR-703. The play's transform automation, for the seek replay to re-apply when it records HIST.
//
// A play applies the timeline to the parameter finals before the entities step and the scene
// flattens, so a node keyed across the valley is drawn where its track puts it. The replay applies
// no timeline (ADR-700 keys only what the simulation reads), so without this a scrubbed trail on a
// keyed node would be drawn from the node's authored spot. This hands the replay the track's value
// at each replayed instant, as a delta on the parameter's base -- for the recording only; nothing
// here reaches the simulation. Seconds-based tracks only: a beat-keyed track's position depends on
// the beat clock, which the replay does not have either.
class TimelineTransformAutomation final : public world::HistoryAutomation {
public:
    explicit TimelineTransformAutomation(const params::Timeline& timeline) : timeline_(timeline) {}

    [[nodiscard]] bool transformOfBase(const params::IParameter& param, double seconds, glm::vec3& out) const override {
        if (!timeline_.enabled) {
            return false;
        }
        bool any = false;
        const std::size_t count = std::min<std::size_t>(param.componentCount(), 3);
        for (std::size_t c = 0; c < count; ++c) {
            out[static_cast<int>(c)] = param.baseComponent(c);
        }
        for (const params::Track& track : timeline_.tracks()) {
            if (!track.enabled || track.param != &param || track.timeBase != params::TimeBase::Seconds) {
                continue;
            }
            const params::KeyValue value = track.evaluate(seconds);
            const auto apply = [&](std::size_t c, float v) {
                float& now = out[static_cast<int>(c)];
                now = params::limited(param, c, params::applyTrackMode(track.mode, now, v)); // as `Timeline::apply` sets it
            };
            if (track.component >= 0) {
                if (static_cast<std::size_t>(track.component) < count) {
                    apply(static_cast<std::size_t>(track.component), value[0]);
                }
            } else {
                for (std::size_t c = 0; c < count; ++c) {
                    apply(c, value[c]);
                }
            }
            any = true;
        }
        return any;
    }

    // Every seconds-based track that could move a node, hashed, so an edited key drops the
    // checkpoints the history was recorded under. Conservative: a track on any `.../position`,
    // `rotation` or `scale` path counts whether or not a subscribed node reads it.
    [[nodiscard]] std::uint64_t key() const override {
        std::uint64_t h = 0x7472616e73ull;
        const auto mix = [&h](std::uint64_t v) { h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2); };
        const auto bits = [](double d) {
            std::uint64_t u = 0;
            std::memcpy(&u, &d, sizeof u);
            return u;
        };
        if (!timeline_.enabled) {
            return h;
        }
        for (const params::Track& track : timeline_.tracks()) {
            const std::string_view target = track.target;
            if (!(target.ends_with("/position") || target.ends_with("/rotation") || target.ends_with("/scale") ||
                  target.ends_with("/visible") || // ADR-3231: what is hidden touches nothing
                  target.ends_with("/lift"))) {   // ADR-3260: what floats, and all that is on it
                continue;
            }
            for (const char c : target) {
                mix(static_cast<unsigned char>(c));
            }
            mix(static_cast<std::uint64_t>(track.enabled) | (static_cast<std::uint64_t>(track.mode) << 1) |
                (static_cast<std::uint64_t>(track.timeBase) << 4) |
                (static_cast<std::uint64_t>(track.component + 1) << 8));
            mix(bits(track.loopLength));
            for (const params::Key& key : track.keys) {
                mix(bits(key.time));
                mix(static_cast<std::uint64_t>(key.interp));
                for (int c = 0; c < 4; ++c) {
                    mix(bits(static_cast<double>(key.value[static_cast<std::size_t>(c)])));
                    mix(bits(static_cast<double>(key.tangentIn[static_cast<std::size_t>(c)])));
                    mix(bits(static_cast<double>(key.tangentOut[static_cast<std::size_t>(c)])));
                }
            }
        }
        return h;
    }

private:
    const params::Timeline& timeline_;
};

} // namespace

// The camera's velocity, in metres per timeline second.
//
// **A finite difference in timeline seconds, never in frame deltas.** A beam pointed where the
// camera is going has to point the same way in a 30 fps offline render and in a 144 Hz window, and a
// frame-to-frame difference does not: it is `speed * deltaTime`, and deltaTime is whatever the
// machine managed. The camera is a baked `camera/position` track (ADR-075), which is a pure function
// of time, so the honest answer is to evaluate it twice a fixed step apart.
//
// Zero when the camera is not automated, which is the truthful answer for a camera that is wherever
// somebody last dragged it: there is no trajectory to read.
glm::vec3 Engine::cameraVelocityOnTimeline() const {
    constexpr double kStep = 1.0 / 60.0; // one 60 Hz frame: short enough to be local, long enough to
                                         // survive the float precision of a key value
    const params::Track* track = timeline_.findTrack("camera/position", -1);
    if (track == nullptr || !track->enabled || track->keys.size() < 2) {
        return glm::vec3(0.0f);
    }
    const double now = timelineClock_.at(track->timeBase);
    // Beats per second when the track is keyed in beats, so the result is still metres per *second*.
    const double scale = track->timeBase == params::TimeBase::Beats
                             ? (sourceContext_.tempoBpm > 1.0f ? sourceContext_.tempoBpm / 60.0 : 2.0)
                             : 1.0;
    const params::KeyValue a = track->evaluate(now - kStep * scale);
    const params::KeyValue b = track->evaluate(now);
    const glm::vec3 delta(b[0] - a[0], b[1] - a[1], b[2] - a[2]);
    return delta / static_cast<float>(kStep);
}

// The aurora's spectrum, folded from the analysis frame into `kAuroraBands` log-spaced bins.
//
// **This is the one place an effect reads audio directly, and it is deliberate.** The rule
// `world/effect_params.hpp` states -- audio reaches an effect as a modulation route, never as a hook
// -- holds for every scalar an aurora has, and `defaultEffectRoutes` is what implements it. It
// cannot hold for the curtain's *shape*, because that is sixteen numbers across the sky and a route
// carries one. So the vector rides in the resolution context instead, and it is read from
// `latestFrame()` -- the same frame the signal bus, the material inputs and the camera director all
// read, published by the same code in both modes.
//
// That is what keeps it deterministic. Offline, `clock_.latest` is `frames[cursor - 1]` of a precomputed
// `AnalysisTrack`, a pure function of the render time; live, it is the runner's newest. Neither
// integrates state here, and nothing below reads a frame counter.
//
// Log-spaced because hearing is: sixteen linear slices of a 1025-bin spectrum would put thirteen of
// them above 6 kHz, where a curtain has nothing to show.
void Engine::updateAuroraSpectrum() {
    auroraSpectrum_.fill(0.5f); // the neutral value: an ordinary curtain when there is no music
    const analysis::AnalysisFrame& f = clock_.latest;
    if (f.magnitude.empty()) {
        return;
    }
    const float nyquist = static_cast<float>(analyzerConfig_.sampleRate) * 0.5f;
    if (!(nyquist > 0.0f)) {
        return;
    }
    constexpr float kLowHz = 40.0f;
    constexpr float kHighHz = 12000.0f;
    const float bins = static_cast<float>(f.magnitude.size());
    const float logLow = std::log(kLowHz);
    const float logSpan = std::log(std::min(kHighHz, nyquist)) - logLow;
    for (std::size_t i = 0; i < world::kAuroraBands; ++i) {
        const float t0 = static_cast<float>(i) / static_cast<float>(world::kAuroraBands);
        const float t1 = static_cast<float>(i + 1) / static_cast<float>(world::kAuroraBands);
        const float hz0 = std::exp(logLow + logSpan * t0);
        const float hz1 = std::exp(logLow + logSpan * t1);
        const auto binOf = [&](float hz) {
            return std::clamp(static_cast<std::size_t>(hz / nyquist * bins), std::size_t{0},
                              f.magnitude.size() - 1);
        };
        const std::size_t b0 = binOf(hz0);
        const std::size_t b1 = std::max(binOf(hz1), b0 + 1);
        float sum = 0.0f;
        std::size_t n = 0;
        for (std::size_t b = b0; b < b1 && b < f.magnitude.size(); ++b) {
            sum += f.magnitude[b] * f.magnitude[b];
            ++n;
        }
        // Root-mean-square over the slice, then a fixed compression. A *fixed* curve rather than a
        // running normaliser on purpose: `AnalysisFrame::bands` is already auto-gained with a 4 s
        // decay, and an aurora whose sixteen bins each had their own AGC would breathe in sixteen
        // directions and read as noise rather than as a spectrum.
        const float rms = n > 0 ? std::sqrt(sum / static_cast<float>(n)) : 0.0f;
        auroraSpectrum_[i] = std::clamp(std::sqrt(rms) * 1.9f, 0.0f, 1.0f);
    }
}

// §68, one field many subscribers: everything this scene publishes, rebuilt each frame.
//
// This function is the whole of why the field bus is not another thing that exists and is never
// reached. `defaultEffectRoutes` was correct for a year with no caller (ADR-385/392), and a
// bus nobody published into would have been the same defect wearing a newer word. So it is called
// from `updateAtmosphericEffects`, on the shipping path, before the resolve that reads it -- and
// the test that proves an effect's subscription reaches its picture goes through this call rather
// than around it.
//
// **The publish is of AUTHORED fields, before the resolve, and that ordering is a decision.** A
// vortex's drawn centre may be leaned by its own subscription, which is not known until the resolve
// has run -- so publishing the drawn funnel would need two passes, and a vortex that subscribed to
// itself would need a third. Publishing the authored funnel makes the bus a function of the scene
// rather than of the frame's own output, which is the only version of this with no fixed point in
// it. The difference a subscriber sees is exactly the lean, which is zero unless that funnel is
// itself subscribed, and is bounded at a fifth of its radius when it is.
void Engine::publishFields() {
    scene::Scene& live = controller_->scene();
    fieldBus_.clear();

    // ADR-055's wind, whatever the environment says -- including when it is off. A disabled wind
    // packs to `dir.w == 0` and samples as a flat zero, so a subscriber to a calm world gets a
    // still field rather than a dead name, and switching the wind on in the panel makes every
    // subscriber move without anything being re-resolved.
    fieldBus_.publishWind(std::string(world::fields::kWindField), wind::packWind(live.environment.wind));

    // ADR-388's funnels. One per vortex EFFECT rather than one for "the vortex", because the name
    // is the effect's and a scene may author several even though only the first is marched --
    // subscribing to the second is then a thing an artist can express and a thing the report can
    // explain, rather than a silent mismatch between what the panel lists and what resolves.
    for (const world::EffectInstance& e : effects_) {
        if (e.kind != world::EffectKind::Vortex || !e.enabled || !e.vortex.active()) {
            continue;
        }
        // ADR-562, and this site was BROKEN before it. It hand-copied `world::Vortex` into a
        // `vortex::VortexField` member by member -- and copied **17 of the 24**, omitting
        // `eyeWallWidth`, `eyeWallGain`, `bandArms`, `bandPitchDegrees`, `bandDepth`,
        // `bandHarmonic` and `cloudNoise`: every one of Vortex 2.0's macro-structure controls.
        //
        // So the field this bus PUBLISHED was a different shape from the one the march drew -- no
        // eye wall, no spiral bands, the fBM stack at full weight -- and anything subscribing to a
        // vortex through `fieldBus_` has been following a funnel that does not exist on screen.
        // ADR-388's whole premise is one description of the medium that everything can ask; a
        // second hand-written copy of it is how that premise quietly stops being true, which is
        // ADR-401's finding for the third time in this family (the renderer's clamps, then the
        // renderer's conversion, now this).
        //
        // Composing the field removes the copy rather than correcting it. There is nothing left
        // here to fall behind.
        fieldBus_.publishVortex(world::fields::vortexFieldName(e.id), vortex::packVortex(e.vortex.field));
    }

    // The loud half. A subscription naming a field nobody publishes is this repository's signature
    // defect in a new place, so it is said out loud -- once per name, because a message repeated at
    // frame rate is a message nobody reads, which is the same failure from the other end.
    std::vector<std::string> names;
    std::vector<world::fields::Subscription> subs;
    names.reserve(effects_.size());
    subs.reserve(effects_.size());
    for (const world::EffectInstance& e : effects_) {
        names.push_back(e.name);
        subs.push_back(e.flow);
    }
    for (const world::fields::DeadSubscription& dead : fieldBus_.unresolved(names, subs)) {
        const std::string key = dead.subscriber + " -> " + dead.field;
        if (std::find(reportedDeadFields_.begin(), reportedDeadFields_.end(), key) !=
            reportedDeadFields_.end()) {
            continue;
        }
        reportedDeadFields_.push_back(key);
        log::warn("effect '{}' subscribes to field '{}', which this scene does not "
                  "publish; its flow influence does nothing. Published: {}",
                  dead.subscriber, dead.field, fmt::join(fieldBus_.names(), ", "));
    }
}

// ADR-702: the one evaluator. Resolves this frame's effects -- every owner's, every type's -- into
// the scene's render contributions.
//
// Called from `update()` after the camera has been placed and after the modulation routes have run,
// so the numbers it reads are this frame's finals and the camera it reads is this frame's camera.
// Everything it does is a pure function of the transport second, which is what keeps an offline
// render of second N identical to a playthrough of second N (ADR-091).
//
// The shape is ADR-702 §28's: apply the parameters, build ONE context, then ask each render stage's
// builder for its contribution. The builders walk `effectOrder_` (render stage, priority, stack
// position -- computed when the list changed, so nothing here allocates) and each writes the status
// of the instances it owns. Stages are not forced through one implementation: the surface waves
// are a per-fragment term in the lit pass, the sky is a far-plane draw, the media are marched --
// and all three coexist because each writes its own block of the frame and its own slots in it.
// ADR-947. The director's schedule wins whenever there is one, so Song mode and every baked cut
// gate exactly as before; otherwise the authored camera track is read as the schedule.
std::span<const world::ShotSpan> Engine::effectShots() const {
    if (!shotSpans_.empty()) {
        return shotSpans_;
    }
    const scene::Composition* comp = composition();
    if (comp == nullptr) {
        return {};
    }
    AuthoredCutCache& cache = authoredCut_;
    const bool continuous = comp->continuousTake();
    if (!cache.valid || cache.generation != sceneGeneration_ || cache.continuousTake != continuous ||
        !(cache.direction == comp->cameraDirection())) {
        cache.valid = true;
        cache.generation = sceneGeneration_;
        cache.continuousTake = continuous;
        cache.direction = comp->cameraDirection();
        cache.spans.clear();
        if (!continuous) {
            // Where a subject stands, from the document rather than the live frame, so the spans are
            // the same whenever they are derived: a hero's authored point, else a root node's
            // authored position. Only a `FocusHero` endpoint whose subject is not a hero reads it
            // (wave_effect.cpp `resolveEndpoint`, `resolveTravelTarget`); an entity-owned pulse
            // spreads from its owner's live position whatever this says.
            const std::vector<world::HeroPoint> heroes = comp->authoredHeroes();
            const auto locate = [&](std::string_view name, glm::vec3& at, float& radius) {
                for (const world::HeroPoint& h : heroes) {
                    if (h.name == name) {
                        at = h.position;
                        radius = h.radius;
                        return true;
                    }
                }
                if (const scene::CompositionNode* node = comp->findNode(std::string(name));
                    node != nullptr && node->parent.empty()) {
                    at = node->transform.position;
                    return true;
                }
                return false;
            };
            cache.spans = scene::authoredShotSpans(cache.direction, locate);
        }
    }
    return cache.spans;
}

bool Engine::effectShotsFromAuthoredCut() const { return shotSpans_.empty() && !effectShots().empty(); }

void Engine::serviceSignalTriggers() {
    // ADR-1061. A file's events are a function of the piece and are derived once; live input's (and any signal
    // that is not a function of the piece) are recorded from the bus as they fire. Changing what is analysed, or
    // turning live input on or off, starts both again.
    const bool live = liveSonic_.running() || input_ != nullptr;
    std::uint64_t key = sonic_ ? sonic_->key() : 0;
    key ^= reinterpret_cast<std::uintptr_t>(track_.get()) + 0x9e3779b97f4a7c15ull + (key << 6) + (key >> 2);
    key ^= (track_ ? track_->frames().size() : 0) + 0x9e3779b97f4a7c15ull + (key << 6) + (key >> 2);
    key ^= (live ? 1u : 2u) + 0x9e3779b97f4a7c15ull + (key << 6) + (key >> 2);
    for (const std::string& fed : contactFeeds_) { // ADR-3256
        key ^= std::hash<std::string>{}(fed) + 0x9e3779b97f4a7c15ull + (key << 6) + (key >> 2);
    }
    if (key != signalTriggerKey_) {
        triggerClock_.resetSignals();
        signalDeriver_.clear();
        signalTriggerKey_ = key;
        contactSignalsRevision_ = ~std::uint64_t{0};
    }
    if (auto* comp = composition(); comp != nullptr && !contactSignals_.empty()) {
        // ADR-3238: a contact's events follow from the contact log, live or not.
        const auto& sent = comp->contactSignals(timelineClock_.seconds, stagingStep_);
        if (comp->contactSignalsRevision() != contactSignalsRevision_) {
            contactSignalsRevision_ = comp->contactSignalsRevision();
            for (const ContactSignalId& signal : contactSignals_) {
                std::vector<world::TriggerOnset> onsets;
                if (const auto it = sent.find(signal.name); it != sent.end()) {
                    for (const auto& e : it->second) {
                        onsets.push_back({e.at, e.strength});
                    }
                }
                for (std::size_t k = 0; k < contactFeeds_.size(); ++k) {
                    if (contactFeeds_[k] == signal.name) { // ADR-3256: as the piece has it, like a song's: not as the controls stand
                        std::vector<world::TriggerOnset> hits = onsets;
                        std::erase_if(hits, [&](world::TriggerOnset& o) {
                            o.strength = sonic::shapeHit(hitOfContact(o.strength), sonic_ ? sonic_->response.controls : sonic::ResponseControls{});
                            return !(o.strength > 0.0f);
                        });
                        triggerClock_.setDerivedSignal(std::string("response.") + audio::kFeedHitNames[k], std::move(hits));
                    }
                }
                triggerClock_.setDerivedSignal(signal.name, std::move(onsets));
            }
        }
    }
    for (const std::string& name : triggerClock_.pendingSignals()) {
        if (!live) {
            if (auto events = signalDeriver_.derive(name, track_.get(), sonic_.get())) {
                triggerClock_.setDerivedSignal(name, std::move(*events));
                continue;
            }
        }
        triggerClock_.setRecordedSignal(name);
    }
    triggerClock_.recordSignals(bus_, timelineClock_.seconds);
}

world::EffectContext Engine::effectContext(const world::EffectSceneQuery* scene) const {
    const scene::Scene& live = controller_->scene();
    world::EffectContext ctx;
    ctx.seconds = timelineClock_.seconds;
    ctx.cameraPosition = live.camera.position;
    ctx.cameraTarget = live.camera.target;
    const glm::vec3 aim = live.camera.target - live.camera.position;
    ctx.cameraForward = glm::length(aim) > 1e-5f ? glm::normalize(aim) : glm::vec3(0.0f, 0.0f, -1.0f);
    ctx.cameraVelocity = cameraVelocityOnTimeline();
    ctx.shots = effectShots(); // ADR-947: the director's schedule, else the authored cut
    ctx.scene = scene;
    if (const auto* comp = composition()) {
        ctx.heroes = comp->heroes();
    }
    ctx.spectrum = auroraSpectrum_;
    ctx.fieldBus = &fieldBus_;
    // Wave 2 (TRIGGER): beats and onsets from the offline track, the sequence's markers, HIST.
    triggerClock_.bind(track_.get(), sequence_.markers, &historyBank_, ctx.seconds, meter(),
                       grid_.beats.beatTimes);
    ctx.triggers = &triggerClock_;
    return ctx;
}

void Engine::updateEffects(EffectPhase phase) {
    scene::Scene& live = controller_->scene();
    if (phase == EffectPhase::BeforeScene) {
        // ---- the Geometry stage, before the flatten (rendering-architecture §3) --------------------
        // The parameters are applied here, once for the frame: the routes have run, so these are this
        // frame's finals, and nothing between here and `AfterScene` writes an effect parameter.
        transformFrame_.count = 0;
        transformFrame_.dropped = 0;
        if (!effects_.empty()) {
            world::applyEffectParameters(effectParams_, effects_);
            if (effectStatus_.size() != effects_.size()) {
                effectStatus_.assign(effects_.size(), world::EffectStatus::Dormant);
            }
            if (effectStatusReason_.size() != effects_.size()) {
                effectStatusReason_.assign(effects_.size(), std::string());
            }
            // Reasons are rewritten every frame; clearing keeps the strings' storage.
            for (std::string& r : effectStatusReason_) {
                r.clear();
            }
            // No scene query: this frame's drawn transforms do not exist yet, and last frame's are
            // not an input a Geometry type may have (it would lag, and differ between play and scrub).
            const world::EffectContext ctx = effectContext(nullptr);
            // RenderStage::Geometry -- XFORM offsets (Orbit, Spiral, Float, Shake, Bounce).
            world::buildTransformFrame(effects_, ctx, transformFrame_, effectOrder_, effectStatus_,
                                       effectStatusReason_);
        }
        // Every frame, so a replaced composition is handed the frame too; an empty frame is the
        // flatten exactly as it was without XFORM.
        if (auto* comp = composition()) {
            comp->setEffectOffsets(&transformFrame_);
        }
        return;
    }
    if (effects_.empty()) {
        live.waves = world::WaveFrame{};
        live.atmospherics = world::AtmosphericFrame{};
        live.distortion.count = 0; // ADR-703: DF's gate -- no producer, nothing touched
        live.pulses.count = 0;     // ADR-2124
        live.distortion.dropped = 0;
        // An emitter's system lives in the scene's particle list, so "no effects" has to take it
        // back out; the builder removes every `fx:` system whose instance is gone.
        world::buildParticleFrame({}, world::EffectContext{}, live.particles, {}, {}, {});
        live.entityFx.clear();
        live.ribbons.vertices.clear(); // capacity kept: no allocation when a trail comes back
        live.ribbons.strips.clear();
        live.ribbons.dropped = 0;
        live.stars = world::StarField{};
        live.shells.clear(); // capacity kept, as the ribbons'
        return;
    }
    // The parameters were applied, and the status table sized and its reasons cleared, by the
    // `BeforeScene` phase this frame; the Geometry stage's statuses are already written.
    updateAuroraSpectrum();
    publishFields();

    CompositionEffectScene sceneAdapter(composition(), &historyBank_, effects_, effectOrder_);
    const world::EffectContext ctx = effectContext(&sceneAdapter);
    sceneAdapter.setContext(&ctx);
    if (effectStatus_.size() != effects_.size() || effectStatusReason_.size() != effects_.size()) {
        // Only if the list changed between the phases, which nothing in `update` does.
        effectStatus_.assign(effects_.size(), world::EffectStatus::Dormant);
        effectStatusReason_.assign(effects_.size(), std::string());
    }
    // RenderStage::Material -- the surface waves.
    world::buildWaveFrame(effects_, ctx, live.waves, effectOrder_, effectStatus_);
    // RenderStage::Sky and RenderStage::Volumetric -- comets, auroras and placed media.
    world::buildAtmosphericFrame(effects_, ctx, live.atmospherics, effectOrder_, effectStatus_);
    // RenderStage::ScreenSpace -- DF distortion proxies (Space Warp).
    world::buildDistortionFrame(effects_, ctx, live.distortion, effectOrder_, effectStatus_,
                                effectStatusReason_);
    // ADR-2124: the Shockwaves that travel through the world, for the vertex stages, the surfaces and the clouds.
    world::buildPulseFrame(effects_, ctx, live.pulses, effectOrder_);
    // RenderStage::Particles -- effect-owned particle systems (EMIT, ADR-703).
    world::buildParticleFrame(effects_, ctx, live.particles, effectOrder_, effectStatus_, effectStatusReason_);
    // RenderStage::Material -- per-entity lanes (FXL), and the spill lights they request (LIGHTMOD).
    world::buildEntityFxFrame(effects_, ctx, live.entityFx, effectOrder_, effectStatus_, effectStatusReason_);
    // RenderStage::Particles -- ADR-703's camera-facing strips (Trail), RIBBON over HIST.
    world::buildRibbonFrame(effects_, ctx, historyBank_, live.ribbons, effectOrder_, effectStatus_,
                            effectStatusReason_);
    // RenderStage::Particles -- Wave 3's analytic proxy shells (Plasma, Energy Shield, Force Field).
    // After the lanes: a plasma's core light takes what the lanes' spills left of LIGHTMOD's pool.
    world::buildShellFrame(effects_, ctx, live.shells, live.entityFx.lights, effectOrder_, effectStatus_,
                           effectStatusReason_);
    // RenderStage::Sky -- the star field (Stars, Wave 2), in place of the background's fixed stars.
    world::buildStarField(effects_, ctx, live.stars, effectOrder_, effectStatus_, effectStatusReason_);
    // An instance attached to an entity the scene does not have is reported as such, whatever its
    // builder said: "orphaned" is the actionable answer, "dormant" would send somebody looking at
    // its timing.
    std::uint32_t dropped = 0;
    for (std::size_t i = 0; i < effects_.size(); ++i) {
        if (effects_[i].owner.kind != world::EffectTarget::World && !effectOwnerExists(effects_[i].owner)) {
            effectStatus_[i] = world::EffectStatus::Orphaned;
            effectStatusReason_[i] = fmt::format("{} '{}' is not in this scene.",
                                                 world::effectTargetName(effects_[i].owner.kind),
                                                 effects_[i].owner.name);
        }
        if (effectStatus_[i] == world::EffectStatus::Dropped && effectStatusReason_[i].empty()) {
            // The generic sentence; a builder that knows more (which budget, how full) wrote its own.
            if (const world::EffectSchema* schema = world::effectSchema(effects_[i].kind)) {
                effectStatusReason_[i] = fmt::format("The {} stage's GPU capacity was full this frame.",
                                                     world::renderStageName(schema->stage));
            }
        }
        dropped += effectStatus_[i] == world::EffectStatus::Dropped ? 1u : 0u;
    }
    // ADR-562/702: say it out loud, once per changed count rather than per frame. Before ADR-562 a
    // fog bank and a vortex authored together rendered byte-identical to whichever came first, and
    // the one counter that knew was read by nothing.
    if (dropped != lastEffectDropped_) {
        lastEffectDropped_ = dropped;
        if (dropped > 0) {
            log::warn("{} effect(s) are active but not drawn: their render stage's GPU capacity is "
                      "full (surface waves {}, comets {}, auroras {}, placed media {}, distortion "
                      "proxies {}, ribbon vertices {}, effect particle systems {}, shells {}). The "
                      "Effects panel marks which, and says why.",
                      dropped, world::kMaxGpuWaves, world::kMaxGpuComets, world::kMaxGpuAuroras,
                      world::kMaxMedia, world::kMaxDistortionProxies, world::kRibbonVertexBudget,
                      world::kMaxEffectParticleSystems, world::kMaxShells);
        }
    }
    lastMediaDropped_ = live.atmospherics.mediaDropped;
    // The §12 quality control. Offline renders get the full march; live playback takes two thirds of
    // it, which is a difference nobody sees on a moving comet and a third of the tail's cost.
    live.atmospherics.cometSteps = mode_ == EngineMode::Offline ? 28u : 18u;

    // Logged on the edge rather than per frame: "why is my effect not firing" is a question about
    // when it started and stopped, and a line per frame would bury the answer.
    if (live.waves.count != lastWaveCount_) {
        lastWaveCount_ = live.waves.count;
        log::debug("surface waves: {} live at {:.2f}s", live.waves.count, ctx.seconds);
    }
    const std::uint32_t total = live.atmospherics.cometCount + live.atmospherics.auroraCount;
    if (total != lastAtmosphericCount_) {
        lastAtmosphericCount_ = total;
        log::debug("sky effects: {} comet(s), {} aurora(s) live at {:.2f}s",
                   live.atmospherics.cometCount, live.atmospherics.auroraCount, ctx.seconds);
    }
}

// ADR-216's seam, connected at last.
//
// `firedEvents()` has existed since ADR-098 and, until now, **nothing in the shipping application
// read it**. Only a test did. That was not an oversight: the comment on `firedEvents()` refuses to
// let the engine invent a meaning for an EntityAction, because a second interpretation of the event
// stream is exactly the duplication the design was avoiding.
//
// The refusal was right and the consequence was that the whole path was inert -- a section could
// generate an event, the event could fire, and nothing moved. So the meaning lives in ONE place that
// is not here (`seq::actionFromEvent`), and this function does the only thing left: hand what that
// returns to the action system. The engine still does not decide what a verb is; it decides who to
// ask, which is its job.
//
// A firing whose verb does not resolve is reported once and dropped. Once, because these repeat
// every occurrence of a section name and a per-frame log would bury the run; reported, because a
// section that was supposed to make something happen and made nothing happen is the silent failure
// this repository keeps paying for.
void Engine::applySectionActions() {
    if (firedEvents_.empty()) {
        return;
    }
    scene::Composition* composition = this->composition();
    if (composition == nullptr) {
        return;
    }
    for (const seq::FiredEvent& fired : firedEvents_) {
        if (fired.eventIndex >= sequence_.events.size()) {
            continue;
        }
        const seq::SequenceEvent& event = sequence_.events[fired.eventIndex];
        if (event.what.kind != seq::EventActionKind::EntityAction) {
            continue;   // a Notify belongs to the host, exactly as before
        }
        if (directedEvents_.contains(fired.eventIndex)) {
            continue;   // ADR-824: the composition gives this order itself, at its second, on both paths
        }
        auto directed = seq::actionFromEvent(event.what.target, event.what.value, event.what.argument);
        if (!directed) {
            // Not necessarily a mistake. `section_performance.hpp` says the verb vocabulary belongs to
            // the Director layer, and a host that reads `firedEvents()` itself may define verbs this
            // engine has no action for -- `test_sequence_project` does exactly that with `walkTo`.
            // So this says what was skipped and why without calling it broken, once per event id,
            // and a genuine typo still surfaces instead of vanishing.
            if (sectionActionProblems_.insert(event.id).second) {
                log::info("section event '{}' not applied here ({}); a host reading firedEvents() "
                          "may own this verb",
                          event.id, directed.error().message);
            }
            continue;
        }
        // ADR-093: a seek re-delivers a standing intent rather than replaying it as news. The action
        // system is told the same thing either way -- what differs is that a restored firing is the
        // character being put back where the piece says it already is, so it must not queue behind
        // whatever it was doing before the jump.
        auto& world = composition->entityWorld();
        const double now = timelineClock_.seconds;
        const bool found = directed->release ? world.release(directed->entity, now)
                           : directed->goal  ? world.setGoal(directed->entity, directed->goalSubject,
                                                             directed->goalAffordance, now)
                                             : world.direct(directed->entity, {directed->action}, now);
        if (!found) {
            if (sectionActionProblems_.insert(event.id).second) {
                log::warn("section event '{}': nothing here is called '{}'", event.id,
                          directed->entity);
            }
        }
    }
}

void Engine::update(const FrameTime& time) { updateImpl(time, false); }

void Engine::updateDrivers(const FrameTime& time) { updateImpl(time, true); }

void Engine::updateImpl(const FrameTime& time, bool driversOnly) {
    if (beforeFrame_ && !driversOnly) {
        beforeFrame_(time.renderTime);
    }
    const auto start = std::chrono::steady_clock::now();
    bool newFrame = false;
    if (rereadUnderPlayhead_) {
        replayRereadScene();
    }
    if (cameraMove_) {
        // ADR-2770: this frame's pose of the render's own camera move, before the composition draws through it.
        if (scene::Composition* comp = composition(); comp != nullptr) {
            comp->setEditorCamera(scene::evaluateCameraMove(
                cameraMove_->move, time.renderTime - cameraMove_->startSeconds, cameraMove_->durationSeconds));
        }
    }
    if (liveSonic_.running()) {
        // ADR-1025: the live clock's reading for this frame, taken before the MIDI is drained, so every message
        // drained this frame is at or before the instant the frame publishes.
        liveFrameNs_ = takeRun_ != nullptr ? take::replayHostNs(takeRun_->nanos) : sonic::hostNowNs();
        liveFrameSeconds_ = liveSonic_.seconds(liveFrameNs_);
    }
    hearHarmonyKeys(); // ADR-3397: likewise

    // ADR-186: the frame's detail policy, written before anything reads it. Applied every frame
    // rather than once at the setter, because a controller may replace its scene (a project load,
    // a reimport) and the policy is the engine's, not that scene's -- the same reason the quality
    // tier is pushed to the renderer per frame.
    if (controller_) {
        controller_->scene().detailLimits = detailLimits_;
    }

    // ADR-896: a sequence's Beat and Bar events were resolved against the meter it was baked with. A
    // meter changed since -- pinned in the Parameters panel, or a new track's estimate -- re-bakes
    // it, so the editor's events land where a render of the saved project puts them. Only a
    // sequence that has such events pays for it; a render never changes its meter mid-film.
    if (installedEventsUseMeter_ && !(installedMeter_ == meter())) {
        if (auto r = installSequence(); !r) {
            log::warn("sequence: {}", r.error().message);
            noteBindingProblem(r.error().message);
        }
    }

    if (takeRun_ != nullptr) {
        // ADR-3337: the take's transport lines, on the take's clock, in either mode.
        transport_.setMode(TransportMode::Offline);
        transport_.setOfflinePosition(takeRun_->position);
    } else if (mode_ == EngineMode::Offline) {
        // The offline position, taken from whatever clock produced this frame. No clamp, no loop and
        // no end rule: a render of 0..120 s against 30 s of audio renders 120 seconds, and a loop
        // set for previewing must not silently become part of an export (ADR-102).
        transport_.setMode(TransportMode::Offline);
        transport_.setOfflinePosition(time.renderTime);
    }

    if (mode_ == EngineMode::Live || (takeRun_ != nullptr && input_ != nullptr)) {
        if (runner_ && runner_->acquire()) {
            newFrame = true;
            publishFrame(clock_, bus_, runner_->latest());
            stats_.analysisHopMicros = runner_->averageHopMicros();
            stats_.analysisFrames = runner_->framesProduced();
        } else if (clock_.hasFrame) {
            // No new analysis this render frame: keep continuous values, drop the event pulses.
            audioSignals_.clearEvents(bus_);
        } else {
            audioSignals_.publishSilence(bus_);
        }
    } else if (track_ && !track_->empty()) {
        // ADR-870: the same function a seek's replay runs, on the live clock and bus.
        const std::size_t probeCursorStart = clock_.analysisCursor; // TEMPORARY: phase 2
        {
            const probe2::Add probeCatchup(probe2::frame().analysisCatchupMs); // TEMPORARY: phase 2
            newFrame = consumeAnalysis(clock_, bus_, time.renderTime);
        }
        probe2::frame().analysisFramesConsumed += clock_.analysisCursor - probeCursorStart;
        if (newFrame) {
            stats_.analysisFrames = clock_.analysisCursor;
        }
    } else {
        audioSignals_.publishSilence(bus_);
    }
    watchInputDevice();
    updateWaveform(time.renderTime);
    if (input_ != nullptr) {
        // ADR-1521: a live input's sources. An offline stem means nothing without its mix playing: inactive, unless a
        // live source of the same key publishes it (its signals are the same names).
        for (const signals::StemSignals& stem : stemSignals_) {
            const bool live = std::any_of(inputSources_.begin(), inputSources_.end(),
                                          [&](const audio::InputSource& s) { return s.key == stem.key; });
            if (!live) {
                stem.publishInactive(bus_);
            }
        }
        publishInputSources();
        publishRoles(bus_); // ADR-1630
        reportInputSources();
        stemPreviousSeconds_ = -1.0;
    } else if (!stems_.empty()) {
        // ADR-1520: a pure function of the instant and the previous one, in both modes (live: the transport second).
        publishStems(bus_, stemPreviousSeconds_, time.renderTime);
        stemPreviousSeconds_ = time.renderTime;
    }
    updateAudioHistory(newFrame); // after the input sources: ADR-1631's live history reads their newest hop

    const auto allocsNow = [] { return static_cast<std::uint32_t>(core::allocCounters().allocations); };
    const std::uint32_t allocsAtStart = allocsNow();
    std::uint32_t allocMark = allocsNow();
    // TEMPORARY (ui-responsiveness phase 2): the same stage boundaries the alloc marks already use.
    auto probeMark = std::chrono::steady_clock::now();
    const auto probeStage = [&probeMark](double& sink) {
        const auto now = std::chrono::steady_clock::now();
        sink += std::chrono::duration<double, std::milli>(now - probeMark).count();
        probeMark = now;
    };

    // Live control first: MIDI clock messages feed this frame's beat clock, transport commands
    // move the position the time signals read, parameter writes precede modulation.
    if (projectGeneration_ != midiKeyProjectGeneration_ && performance_.active()) {
        // ADR-3342: what was played belonged to the other project. (A rollback rebuilds the scene, not the project.)
        performance_.restart(params_);
    }
    if (sceneGeneration_ != midiKeySceneGeneration_ || projectGeneration_ != midiKeyProjectGeneration_) {
        // ADR-1700: another scene or project, so another set of scene-scope MIDI mappings (asked only when one changed).
        midiKeySceneGeneration_ = sceneGeneration_;
        midiKeyProjectGeneration_ = projectGeneration_;
        controlHub_.setSceneKey(midiSceneKey());
    }
    servicePlayingApart();
    controlHub_.update(*this, time);
    if (controlSource().needsAttach()) {
        sources_.attach(bus_, params_); // new control channels: declare and rebind routes
        rebind();
    }
    probeStage(probe2::frame().updControlMs); // TEMPORARY: phase 2
    stats_.allocsControl = allocsNow() - allocMark;
    allocMark = allocsNow();
    updateTimeSignals(time, newFrame); // and music.*, unconditionally (ADR-073)
    publishHarmony(time.renderTime);   // ADR-3397: chord.* and harmony.*, from the notes just published
    updateTimelineClock(time);
    applyCues();
    probeStage(probe2::frame().updSignalsMs); // TEMPORARY: phase 2
    stats_.allocsSignals = allocsNow() - allocMark;
    allocMark = allocsNow();
    if (input_ && inputGain_ != nullptr) {
        input_->setGain(inputGain_->value());
    }
    // What the last step touched and entered, before the sources and the states that a signal can set off. A frame that is drawn again
    // tells them nothing: it carries the same events, and each would count again.
    if (!driversOnly && time.deltaTime > 0.0) {
        publishStagingSignals(time);
    }
    sources_.update(bus_, sourceContext_);
    // ADR-1124: the scene states read the bus AFTER the sources, so a one-frame event a source publishes this
    // frame -- a MIDI noteEvent pad, a control pulse, an envelope's trigger -- reaches a state trigger before the
    // end-of-frame clearEvents() erases it. Before, the states ran ahead of the sources and saw only values that
    // persisted across frames: a pad bound as noteEvent could never change a state. Still before resetFinals, so
    // a transition's preset morph lands on the bases the routes then modulate, as it always did.
    {
        BeatInfo beat;
        beat.beatPulse = bus_.event(timeSignals_.beatPulse);
        beat.barPhase = bus_.value(timeSignals_.barPhase);
        beat.phrasePulse = bus_.event(timeSignals_.phrasePulse);
        beat.sectionPhase = bus_.value(timeSignals_.sectionPhase);
        beat.onset = bus_.event(audioSignals_.onset);
        beat.onsetStrength = bus_.value(audioSignals_.onsetStrength);
        const double bpm = sourceContext_.tempoBpm > 1.0f ? static_cast<double>(sourceContext_.tempoBpm) : 120.0;
        beat.beatSeconds = 60.0 / bpm;
        beat.barSeconds = beat.beatSeconds * static_cast<double>(meter().beatsPerBar);
        const auto step = [&] {
            states_.update(time.renderTime, time.deltaTime, bus_, beat, params_, presets_, &runWrites_);
        };
        if (!states_.empty() && liveReachesPiece()) {
            // ADR-3342: a state a live signal brings on changes the picture, not the project.
            std::vector<std::string> paths;
            for (const SceneState& state : states_.states) {
                if (const params::Preset* preset = presets_.find(state.preset); preset != nullptr) {
                    for (const auto& [path, values] : preset->values) {
                        paths.push_back(path);
                    }
                }
            }
            std::sort(paths.begin(), paths.end());
            paths.erase(std::unique(paths.begin(), paths.end()), paths.end());
            performance_.playPiece(params_, paths, step, [this] { return states_.writesByRun(); });
        } else {
            step();
        }
        bus_.set(stateProgressSignal_, states_.progress());
        bus_.set(stateIndexSignal_, static_cast<float>(std::max(0, states_.currentIndex())));
    }
    if (!driversOnly) {
        refreshTileMotion(); // ADR-1998: the ground's music over the song, before anything stands on the ground
        refreshCrowdMotion(); // ADR-2225: the navigated crowd's parameters over the song, before it walks
    }
    params_.resetFinals();
    performance_.apply(params_); // ADR-3342: what is played while an agent works, over the bases
    timeline_.apply(timelineClock_); // automation: the first modulation layer (ADR-018)
    if (!lookPickers_.empty()) { // ADR-3392: over the timeline and under the routes, which still move what a look set
        lookPickers_.update(lookFrame(timelineClock_.seconds, time.deltaTime, !driversOnly));
        lookPickers_.apply(params_, shaderLayers_);
    }
    // Spatial reactivity, between automation and the routes (ADR-097). After timeline_.apply so a
    // field that follows a baked actor reads the position that actor has *at this instant* --
    // which is what makes such a field a pure function of time, and so scrub-safe and
    // offline-exact (ADR-091). Before applyRoutes because a field's entire output is a gain on a
    // route's depth: run it after and every reaction in the scene is one frame behind its field.
    if (!driversOnly) {
        controller_->updateFields(time, bus_, modulator_);
        // ADR-703 (rendering-architecture §3): the entity-derived signals, from the last completed step,
        // before the routes that read them -- one step of latency, the same in a play and a scrub.
        publishEntitySignals();
        if (!(time.deltaTime > 0.0)) {
            publishStagingSignals(time); // ADR-930: last step's staging beats, as bus events
        }
    }
    modulator_.applyRoutes(bus_, params_, time.deltaTime);
    if (auto* comp = composition()) {
        comp->applyContactPulses(params_, time.renderTime, time.deltaTime > 0.0 ? time.deltaTime : stagingStep_); // ADR-3238
    }
    stepHarmony(time.renderTime); // ADR-3397: before the palette, whose roles it may colour
    // ADR-1043: the palette, after the timeline and the routes that may move its three parameters, and
    // before anything reads the colours it writes.
    if (!palette_.empty()) {
        palette_.step(time.renderTime, bus_); // ADR-1420: the selector (a no-op without one)
        palette_.apply(params_);
        if (palette_.unresolved().size() > paletteReported_) {
            for (std::size_t i = paletteReported_; i < palette_.unresolved().size(); ++i) {
                log::warn("palette: no parameter '{}' to bind", palette_.unresolved()[i]);
            }
            paletteReported_ = palette_.unresolved().size();
        }
    }
    harmony_.apply(params_); // ADR-3397: after the palette, so a colour bound to both follows the chord
    for (; harmonyReported_ < harmony_.unresolved().size(); ++harmonyReported_) {
        log::warn("harmony: no parameter '{}' to colour", harmony_.unresolved()[harmonyReported_]);
    }
    if (driversOnly) {
        // ADR-2393: the parameters a particle system reads stand; the rest of the frame is what this pass exists to skip.
        // The bus's one-frame events end with the frame, as they do at the end of a full update.
        bus_.clearEvents();
        return;
    }
    // Autonomous behaviour, after the routes and before the scene reads the finals (ADR-088): a
    // behaviour's own knobs have been modulated by now, and the offsets it writes land on top of
    // whatever the routes wrote, so a route and a behaviour compose on one property.
    controller_->updateBehaviour(time, bus_);
    postCharacterEvents(); // ADR-828: this step's named completions, before the dispatcher drains
    if (viewportHeight_ > 0) {
        if (auto* comp = composition()) {
            comp->setViewport(viewportWidth_, viewportHeight_);
        }
    }
    // The one part of a sequence a track cannot carry: which clip each actor is in, and the second
    // its phase started from (ADR-089). After updateBehaviour, so a sequence that says what a
    // character is doing wins over a behaviour that guessed; before controller_->update(), which is
    // what poses the rigs. Pure in the clock, so a scrub lands the same pose as a play-through.
    if (auto* comp = composition(); comp != nullptr && !sequence_.actors.empty()) {
        seq::applyAnimation(sequence_, sequenceReport_.events.clips, *comp, timelineClock_.seconds);
    }
    // The two tiers of the event system a track cannot carry (ADR-098). `advanceTo` decides for
    // itself whether the playhead stepped or jumped; the drain is per frame so nothing accumulates
    // when no host is listening.
    sequenceEvents_.advanceTo(timelineClock_.seconds);
    firedEvents_ = sequenceEvents_.drain(timelineClock_.seconds);
    applySectionActions();
    probeStage(probe2::frame().updModulationMs); // TEMPORARY: phase 2
    stats_.allocsModulation = allocsNow() - allocMark;
    allocMark = allocsNow();
    // RenderStage::Geometry (Wave 2, rendering-architecture §3): the XFORM offsets, which the
    // flatten below composes into their owners' transforms -- before it, so children, attachments,
    // effects reading the drawn view and `prevModel` all follow them.
    updateEffects(EffectPhase::BeforeScene);
    // ADR-906: the trigger clock, bound to this frame's transport second before the flatten, which
    // counts every triggered field's clock from it. Binding it again later in the frame is the same
    // frame (`TriggerClock::setFrame`), and it binds here even when the project has no effects.
    triggerClock_.bind(track_.get(), sequence_.markers, &historyBank_, timelineClock_.seconds, meter(),
                       grid_.beats.beatTimes);
    serviceSignalTriggers(); // ADR-1061: derive or record the bus events Signal triggers fire on
    if (auto* comp = composition()) {
        comp->setTriggerClock(&triggerClock_);
        comp->setAudioHistory(audioHistory_); // ADR-1116
        comp->setAnalysisTrack(track_, track_ ? durationSeconds() : 0.0); // ADR-1221
        // ADR-1119: every parameter base and the audio revision -- what a simulation checkpoint must
        // match. The bases, not the finals: modulation moves finals every frame and replays exactly; an
        // edit moves a base and must drop the checkpoints (ADR-700's rule, for the GPU).
        std::uint64_t key = 0xcbf29ce484222325ull;
        const auto mixKey = [&key](std::uint64_t v) { key = (key ^ v) * 0x100000001b3ull; };
        mixKey(audioRevision_);
        mixKey(params_.ordered().size());
        for (const params::IParameter* p : params_.ordered()) {
            for (std::size_t c = 0; c < p->componentCount(); ++c) {
                mixKey(std::bit_cast<std::uint32_t>(p->baseComponent(c)));
            }
        }
        comp->setSimulationInputKey(key);
    }
    if (scene::Composition* const comp = composition()) {
        comp->holdContacts(performing_);
    }
    controller_->update(time);
    // ADR-703: this step's drawn transforms into HIST, after the flattening and before the effects
    // read them -- so a Trail's head and its newest sample are the same instant.
    recordHistory();
    // ADR-912: and whether the camera just cut, by the timeline's say-so.
    markKeyedCameraCut();
    probeStage(probe2::frame().updControllerMs); // TEMPORARY: phase 2
    stats_.allocsController = allocsNow() - allocMark;
    scene::applyPostParameters(postParams_, post_);
    scene::applyTemporalParameters(temporalParams_, temporal_);
    // ---- physical camera (ADR-037) ---------------------------------------------------------
    // After controller_->update() has placed the camera: the lens, the focus tracker's new
    // distance and the exposure block go onto the camera and into the post chain, which applies
    // exposure before bloom (ADR-039). With the defaults the exposure scale is exactly 1 and the
    // lens does not touch the field of view, so scenes authored before this render unchanged.
    scene::applyCameraParameters(cameraParams_, lens_, exposure_, focus_);
    // ADR-2892: Inspect's free viewpoint is for looking at the world, so it never takes the film's fade to black.
    // A keyed or routed grade gain / exposure that has gone below its authored level is lifted back to that level; the
    // film camera and every render are untouched (this runs only while the editor's own viewpoint is on screen).
    if (const scene::Composition* comp = composition(); comp != nullptr && comp->viewingFromEditor()) {
        const auto lift = [](const auto* param, auto& value) { value = glm::max(value, param->base()); };
        if (postParams_.gain != nullptr) {
            lift(postParams_.gain, post_.gain);
        }
        if (cameraParams_.compensation != nullptr) {
            exposure_.compensation = std::max(exposure_.compensation, cameraParams_.compensation->base());
        }
        if (cameraParams_.iso != nullptr) {
            exposure_.iso = std::max(exposure_.iso, cameraParams_.iso->base());
        }
    }
    // ADR-245: a camera's optical identity. When the camera that has the frame states a focal
    // length, the frame is on that lens -- which is what makes "Valley Wide is a 24 mm camera" true
    // of the depth of field and the circle of confusion and not only of the field of view. A camera
    // with no opinion (the default, and every camera in every project written before this) leaves
    // the lens exactly as the `camera/lens/*` parameters set it.
    {
        const scene::ActiveCameraState active = activeCamera();
        if (active.focalLength > 0.0f) {
            lens_.focalLength = active.focalLength;
            lens_.useExplicitFov = false;
        }
        if (active.focusDistance > 0.0f) {
            lens_.focusDistance = active.focusDistance;
        }
    }
    {
        scene::Scene& live = controller_->scene();
        live.camera.lens = lens_;
        live.camera.exposure = exposure_;
        const float deltaSeconds = static_cast<float>(time.deltaTime);
        const float target =
            scene::focusTargetDistance(focus_, live.camera, live.composition, lens_.focusDistance);
        const float tracked = scene::updateFocus(focusState_, target, deltaSeconds, focus_.speed);
        live.camera.lens.focusDistance = tracked;
        post_.lens = live.camera.lens;
        if (post_.dofPhysical || focus_.mode != scene::FocusSettings::Mode::Fixed) {
            post_.focusDistance = tracked;
        }
        post_.exposure = exposure_;
        post_.exposureDeltaSeconds = deltaSeconds;
        post_.exposureReset = cameraStateReset_;
        cameraStateReset_ = false;
        // ADR-040: the shutter now scales the blur inside the post chain (blur length is the
        // screen motion times shutterAngle / 360), so `post_.lens` above is all it needs and
        // post/motionBlur/amount stays exactly as authored.
    }
    controller_->scene().post = post_;
    // ADR-834 (Phase D §36): where each character sits in the finished frame, published after the
    // camera and its lens are final. Read by routes and reactions from the next frame, like every
    // other bus signal; never read by the simulation's own step.
    if (auto* comp = composition()) {
        comp->publishCinematicSignals(bus_);
        comp->publishFieldProbes(bus_); // ADR-1402
    }
    // Without this line every temporal parameter resolves, round-trips and reaches nothing --
    // ADR-039's selective bloom and ADR-035's identifier mask were both shipped missing exactly
    // this assignment, and both were invisible because the feature simply never ran.
    controller_->scene().temporal = temporal_;
    updateEffects(EffectPhase::AfterScene); // every stage after Geometry, against the flattened scene
    {
        shaders::StdUniforms base;
        const auto& f = clock_.latest;
        base.audio[0] = clock_.hasFrame ? f.rms : 0.0f;
        base.audio[1] = clock_.hasFrame ? f.bands[0] : 0.0f;
        base.audio[2] = clock_.hasFrame ? f.bands[2] : 0.0f;
        base.audio[3] = clock_.hasFrame ? f.bands[4] : 0.0f;
        base.audio2[0] = clock_.hasFrame ? f.bands[1] : 0.0f;
        base.audio2[1] = clock_.hasFrame ? f.bands[3] : 0.0f;
        base.audio2[2] = clock_.hasFrame ? std::min(1.0f, f.onsetStrength / 2.0f) : 0.0f;
        base.audio2[3] = static_cast<float>(clock_.beatPhase);
        base.beat[0] = sourceContext_.tempoBpm;
        // ADR-896: the musical beat and the bar phase, as the bus has them.
        base.beat[1] = bus_.value(timeSignals_.beatCount);
        base.beat[2] = bus_.value(timeSignals_.barPhase);
        base.beat[3] = bus_.value(timeSignals_.progress);
        shaderLayers_.update(time, base);
        applySurfaceShaders(); // ADR-3345
    }
    if (keepFrameEvents_) {
        // ADR-1605: what fired this frame, before it is cleared (a fired event of strength 0 reads as a tiny pulse).
        frameEvents_.assign(bus_.size(), 0.0f);
        for (std::size_t i = 0; i < bus_.size(); ++i) {
            const auto id = static_cast<signals::SignalId>(i);
            if (bus_.event(id)) {
                frameEvents_[i] = bus_.value(id) != 0.0f ? bus_.value(id) : 1e-3f;
            }
        }
    }
    bus_.clearEvents();

    probeStage(probe2::frame().updOtherMs); // TEMPORARY: phase 2
    stats_.allocsOther = (allocsNow() - allocsAtStart) - stats_.allocsControl - stats_.allocsSignals -
                         stats_.allocsModulation - stats_.allocsController;
    // T4 for the interaction log -- but not while a seek is still outstanding. The scene this
    // update derived is the scene at the *evaluated* second, and a deferred request has not reached
    // that second yet. Marking presentation here regardless would file every deferred drag frame as
    // a twenty-millisecond interaction, which is the single most flattering lie available to a
    // deferral and exactly what this instrument exists to refuse.
    // Note what this implies and do not paper over it: a UI edit happens inside `ui.build`, which
    // runs after this, so the evaluated consequence of an edit is always one frame later than the
    // edit. That one frame is real and belongs in `input->final visual`.
    if (!seekPending_ && !offMainThread_) {
        core::interactions().markPresentation();
    }
    const auto end = std::chrono::steady_clock::now();
    const double micros = std::chrono::duration<double, std::micro>(end - start).count();
    stats_.modulationMicros = stats_.modulationMicros * 0.9 + micros * 0.1;
}

// ---- ADR-703: HIST and the entity-derived signals -------------------------------------------------

void Engine::refreshHistorySubscriptions() {
    scene::Composition* comp = composition();
    if (comp != historyComposition_) {
        // Another scene: nothing recorded against the last one describes this one.
        historyBank_.clear();
        historyComposition_ = comp;
    }
    if (historyAutomation_ == nullptr) {
        historyAutomation_ = std::make_unique<TimelineTransformAutomation>(timeline_);
    }
    historyBank_.setAutomation(historyAutomation_.get());
    if (comp != nullptr) {
        comp->setHistoryBank(&historyBank_);
    }

    // Who is recorded: the entity owner of every type that reads its owner's motion -- a type in
    // one of the Wave 1 buckets (a Trail's path, a Space Warp's velocity, a Glow's distance) -- as
    // deep as the deepest of them reads; and every entity a route names a signal of. The sky, the
    // media and the surface waves read nothing of their owner's motion, so Glowmere's sixteen
    // hero pulses subscribe nobody.
    std::vector<world::HistorySubscription> wanted;
    for (const world::EffectInstance& e : effects_) {
        if (e.owner.kind != world::EffectTarget::Entity || e.owner.name.empty()) {
            continue;
        }
        const world::EffectSchema* schema = world::effectSchema(e.kind);
        // XFORM (Wave 2) reads nothing of its owner's motion either: it is a function of t alone.
        if (schema == nullptr || world::isAtmosphericBucket(schema->resolve.bucket) ||
            schema->resolve.bucket == world::EffectBucket::Surface ||
            schema->resolve.bucket == world::EffectBucket::Transform) {
            continue;
        }
        wanted.push_back(world::HistorySubscription{e.owner.name, world::ribbonHistorySeconds(e)});
    }
    constexpr std::string_view kEntity = "entity.";
    for (const params::ModRoute& r : modulator_.routes()) {
        const std::string_view src = r.source;
        if (!src.starts_with(kEntity)) {
            continue;
        }
        for (const std::string_view leaf : world::kEntitySignalLeaves) {
            if (src.size() > kEntity.size() + leaf.size() + 1 && src.ends_with(leaf) &&
                src[src.size() - leaf.size() - 1] == '.') {
                wanted.push_back(world::HistorySubscription{
                    std::string(src.substr(kEntity.size(), src.size() - kEntity.size() - leaf.size() - 1)), 0.0f});
                break;
            }
        }
    }
    world::appendEffectHistoryNeeds(effects_, wanted); // Wave 2: Proximity triggers, a Shockwave's release point, a wake
    // ADR-911: the camera rigs' subjects, for the lag and the smoothed reference -- recorded, replayed
    // and checkpointed like any effect owner's, which is what makes the camera seek-exact.
    if (comp != nullptr) {
        comp->appendCameraHistoryNeeds(wanted);
    }
    if (historyBank_.subscribe(wanted) || entitySignals_.size() != historyBank_.ringCount()) {
        // Signals of an entity nobody reads any more go quiet rather than holding their last value.
        for (const EntitySignalIds& old : entitySignals_) {
            for (const signals::SignalId id : old.ids) {
                bus_.set(id, 0.0f);
            }
        }
        entitySignals_.clear();
        for (std::size_t ring = 0; ring < historyBank_.ringCount(); ++ring) {
            EntitySignalIds sig;
            sig.ring = ring;
            const std::string prefix = world::entitySignalPrefix(historyBank_.ringNode(ring));
            // Declared with the ranges parameters-and-modulation.md gives them, so the panel's
            // meters and a route's normalisation have something honest to read.
            static constexpr std::array<std::pair<float, float>, 6> kRanges{
                {{0.0f, 50.0f}, {-50.0f, 50.0f}, {-50.0f, 50.0f}, {-50.0f, 50.0f}, {0.0f, 100.0f}, {0.0f, 500.0f}}};
            for (std::size_t k = 0; k < sig.ids.size(); ++k) {
                sig.ids[k] = bus_.declare(prefix + std::string(world::kEntitySignalLeaves[k]), kRanges[k].first,
                                          kRanges[k].second);
            }
            entitySignals_.push_back(sig);
        }
    }
    if (cameraSpeedSignal_ == signals::kInvalidSignal) {
        cameraSpeedSignal_ = bus_.declare("camera.speed", 0.0f, 50.0f);
    }
}

void Engine::markKeyedCameraCut() {
    const double now = timelineClock_.seconds;
    const double from = cutScanFrom_;
    cutScanFrom_ = now;
    scene::Composition* comp = composition();
    if (comp == nullptr || !std::isfinite(from) || !(now > from) || timeline_.tracks().empty()) {
        return;
    }
    // The tracks that place the picture: the active camera's (and, mid-blend, the outgoing one's)
    // eye, aim and lens. The main camera's channels are the legacy `camera/*` block.
    const scene::ActiveCameraState active = comp->activeCamera();
    const auto prefixOf = [&](scene::CameraId id) -> std::string {
        const scene::CameraRig* rig = comp->cameraDirection().find(id);
        return rig == nullptr || rig->id == scene::kMainCamera ? std::string("camera/")
                                                                 : "cameras/" + rig->slug + "/";
    };
    static constexpr std::array<std::string_view, 8> kPose = {"position",     "target",       "fov",
                                                              "focalLength",  "lens/focalLength",
                                                              "followOffset", "aimOffset",    "splineOffset"};
    const auto jumps = [&](const std::string& prefix) {
        for (const params::Track& track : timeline_.tracks()) {
            if (!track.enabled || !track.target.starts_with(prefix)) {
                continue;
            }
            const std::string_view leaf = std::string_view(track.target).substr(prefix.size());
            if (std::find(kPose.begin(), kPose.end(), leaf) == kPose.end()) {
                continue;
            }
            // Two ramps' worth, so a key time that went through a file and came back a few ULPs
            // longer than the bake wrote it still reads as the cut it is.
            if (track.jumpsWithin(from, now, 2.0 * params::kCutRampSeconds)) {
                return true;
            }
        }
        return false;
    };
    if (jumps(prefixOf(active.camera)) || (active.blending() && jumps(prefixOf(active.previous)))) {
        comp->markCameraCut();
    }
}

void Engine::recordHistory() {
    if (historyBank_.empty()) {
        return;
    }
    if (const scene::Composition* comp = composition()) {
        // The play's finals already carry the timeline, the routes and the entities' offsets: no
        // automation to re-apply.
        comp->recordHistory(historyBank_, timelineClock_.seconds);
    }
}

void Engine::publishEntitySignals() {
    if (cameraSpeedSignal_ != signals::kInvalidSignal) {
        bus_.set(cameraSpeedSignal_, glm::length(cameraVelocityOnTimeline()));
    }
    if (entitySignals_.empty()) {
        return;
    }
    // The camera at the instant of the step the entities are read at. A baked camera track is a
    // pure function of time, so a scrub reads the same distance a play does; a camera nobody keyed
    // is wherever it was last drawn.
    const params::Track* cameraTrack = timeline_.findTrack("camera/position", -1);
    const bool keyed = cameraTrack != nullptr && cameraTrack->enabled && !cameraTrack->keys.empty() &&
                       cameraTrack->timeBase == params::TimeBase::Seconds;
    const glm::vec3 drawnCamera = controller_ ? controller_->scene().camera.position : glm::vec3(0.0f);
    for (const EntitySignalIds& sig : entitySignals_) {
        glm::vec3 velocity(0.0f);
        glm::vec3 acceleration(0.0f);
        float cameraDistance = 0.0f;
        if (sig.ring < historyBank_.ringCount() && historyBank_.sampleCount(sig.ring) > 0) {
            static_cast<void>(historyBank_.velocity(sig.ring, velocity));
            static_cast<void>(historyBank_.acceleration(sig.ring, acceleration));
            const world::HistorySample& last = historyBank_.sample(sig.ring, historyBank_.sampleCount(sig.ring) - 1);
            glm::vec3 camera = drawnCamera;
            if (keyed) {
                const params::KeyValue v = cameraTrack->evaluate(last.t);
                camera = glm::vec3(v[0], v[1], v[2]);
            }
            cameraDistance = glm::length(last.position - camera);
        }
        bus_.set(sig.ids[0], glm::length(velocity));
        bus_.set(sig.ids[1], velocity.x);
        bus_.set(sig.ids[2], velocity.y);
        bus_.set(sig.ids[3], velocity.z);
        bus_.set(sig.ids[4], glm::length(acceleration));
        bus_.set(sig.ids[5], cameraDistance);
    }
}

params::ModRoute* Engine::routeForTarget(const std::string& path) {
    for (auto& route : modulator_.routes()) {
        if (route.target == path) {
            return &route;
        }
    }
    return nullptr;
}

} // namespace avgen::app

namespace avgen::app {

// ---- ADR-1020: the Sonic Garden subsystem --------------------------------------------------------------------------

Result<void> Engine::setSonic(const nlohmann::json& block, const std::filesystem::path& baseDir) {
    clock_.sonic.reset();
    if (block.is_null()) {
        sonic_.reset();
        sonicRevision_ = 0;
        return {};
    }
    auto setup = sonic::SonicSetup::fromJson(block, baseDir);
    if (!setup) {
        sonic_.reset();
        return std::unexpected(setup.error());
    }
    sonic_ = std::make_shared<sonic::SonicSetup>(std::move(*setup));
    sonicRevision_ = 0;
    log::info("sonic: {} notes{}", sonic_->notes.notes.size(),
              sonic_->notesPath.empty() ? std::string(" (no notes file)") : " from " + sonic_->notesPath.filename().string());
    if (sonic_->notesMissing) { // ADR-1667: an optional notes file that is not here
        log::warn("sonic: the optional notes file '{}' is not here: no notes", sonic_->notesPath.string());
    }
    refreshSonicTimbre();
    rebuildFeeds(); // ADR-1580
    syncResponseControls(); // ADR-1062: the response parameters exist before the project's parameters are applied
    return {};
}

void Engine::syncResponseControls() {
    // ADR-1062: `sonic/response/*`, registered while the project has a `sonic` block or live input runs. Their
    // defaults are the block's `response` values; the Live panel's Response sliders edit them.
    if (!sonic_ && !liveSonic_.running()) {
        responseControls_ = sonic::ResponseControls{};
        return;
    }
    const sonic::ResponseControls& d = activeSonicSetup()->response.controls;
    const auto param = [&](const char* path, float fallback, float lo, float hi, float softLo, float softHi) {
        auto* p = params_.findAs<float>(path);
        if (p == nullptr) {
            p = &params_.add(params::ParamDesc<float>{.path = path, .defaultValue = fallback, .hardMin = lo,
                                                      .hardMax = hi, .softMin = softLo, .softMax = softHi});
        }
        return p->value();
    };
    responseControls_.sensitivity = param("sonic/response/sensitivity", d.sensitivity, 0.0f, 1.0f, 0.0f, 1.0f);
    responseControls_.transient = param("sonic/response/transient", d.transient, 0.0f, 1.0f, 0.0f, 1.0f);
    responseControls_.sustain = param("sonic/response/sustain", d.sustain, 0.0f, 1.0f, 0.0f, 1.0f);
    responseControls_.attack = param("sonic/response/attack", d.attack, 0.25f, 4.0f, 0.25f, 4.0f);
    responseControls_.release = param("sonic/response/release", d.release, 0.25f, 4.0f, 0.25f, 4.0f);
}

void Engine::refreshSonicTimbre() {
    if (!sonic_ || !track_ || track_->empty() || sonicRevision_ == audioRevision_) {
        return;
    }
    sonic_->trackFrames = 0;
    // ADR-3071: SonicSetup::analyse's pass, through the analysis cache under the track's own key.
    const auto started = std::chrono::steady_clock::now();
    bool hit = false;
    sonic_->timbre = sonic::analyzeTimbreCached(*track_, trackKey_, sonic_->timbreConfig,
                                                analysis::AnalysisCache::shared(), &hit);
    sonic_->trackFrames = track_->frames().size();
    sonic_->timbreMillis = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    sonicRevision_ = audioRevision_;
    clock_.sonic.reset();
    log::info("sonic: timbre of {} analysis frames in {:.1f} ms{}", sonic_->timbre.size(), sonic_->timbreMillis,
              hit ? " (from the analysis cache)" : "");
}

} // namespace avgen::app

namespace avgen::app {

// ---- ADR-1025: live Sonic input ---------------------------------------------------------------------------------

void Engine::startRunner() {
    // Every live runner gets the timbre tap, dormant until live input is on (one atomic load per frame). The old
    // tap goes only now, after the old runner (reset by the caller) has stopped calling it.
    liveTimbre_ = std::make_unique<sonic::LiveTimbre>(analyzerConfig_,
                                                      sonic_ ? sonic_->timbreConfig : sonic::TimbreConfig{});
    liveTimbre_->setEnabled(liveSonic_.running());
    runner_->setTap(liveTimbre_.get());
    if (takeRun_ == nullptr) {
        runner_->start(); // a take steps it (ADR-3338)
    }
}

Result<void> Engine::setLiveSonic(bool enabled) {
    liveSonicFromEdit_ = false; // ADR-3320: somebody's own switch; `applySonicBlock` marks an edit's after this
    if (!enabled) {
        if (liveSonic_.running()) {
            liveSonic_.end();
            if (liveTimbre_) {
                liveTimbre_->setEnabled(false);
            }
            clock_.sonic.reset();
            log::info("sonic: live input off");
        }
        return {};
    }
    if (mode_ != EngineMode::Live) {
        return fail("live Sonic input needs the live engine");
    }
    if (liveSonic_.running()) {
        return {};
    }
    liveSonic_.begin();
    if (liveTimbre_) {
        // What was queued while it was off is stale; the tap was not producing, but be exact.
        sonic::TimbreSnapshot stale;
        while (liveTimbre_->pop(stale)) {
        }
        liveTimbre_->setEnabled(true);
    }
    liveFrameNs_ = sonic::hostNowNs();
    liveFrameSeconds_ = liveSonic_.seconds(liveFrameNs_);
    log::info("sonic: live input on ({}; audio: {})", sonic_ ? "the project's character" : "the default character",
              input_ ? input_->deviceName() : (runner_ ? std::string("the playing file") : std::string("none yet")));
    return {};
}

Result<void> Engine::applySonicBlock(const nlohmann::json& value, const std::filesystem::path& dir) {
    if (value == sonicBlockJson(dir)) {
        return {}; // unchanged: a rollback never switches what a person switched by hand
    }
    const bool wasLive = projectIsLive();
    if (auto r = setSonic(value, dir); !r) {
        return r;
    }
    if (projectIsLive() != wasLive && mode_ == EngineMode::Live) {
        if (!projectIsLive()) {
            if (auto r = setLiveSonic(false); !r) {
                return r;
            }
        } else if (!liveSonic_.running()) {
            if (auto r = setLiveSonic(true); !r) {
                return r;
            }
            liveSonicFromEdit_ = true; // ADR-3320: the input is the person's to open
        }
    }
    if (!sonic_ && !liveSonic_.running()) {
        // The response controls exist only while the project is live, so that going back leaves nothing behind.
        for (const char* leaf : {"sensitivity", "transient", "sustain", "attack", "release"}) {
            params_.remove(std::string("sonic/response/") + leaf);
        }
    }
    rebind();
    refreshTransport(); // a live project's transport is endless (ADR-1342)
    return {};
}

bool Engine::liveSonicMidi(const control::MidiMessage& message) {
    return liveSonic_.running() ? liveSonic_.midi(message, liveFrameSeconds_) : harmonyKeys_.midi(message, harmonySeconds_);
}

// ---- ADR-3397: the harmony's colours --------------------------------------------------------------------------------

void Engine::hearHarmonyKeys() {
    const double before = harmonySeconds_;
    if (liveSonic_.running() || !harmonyHearsKeys()) {
        if (harmonyKeys_.running()) {
            harmonyKeys_.end();
            harmonyKeys_.frameNotes(liveDefaults_, bus_, 0.0, true); // no note is left on the bus
        }
        harmonySeconds_ = liveFrameSeconds_;
    } else {
        const std::uint64_t now = takeRun_ != nullptr ? take::replayHostNs(takeRun_->nanos) : sonic::hostNowNs();
        if (!harmonyKeys_.running() || harmonyTake_ != takeRun_ || harmonyKeys_.seconds(now) < before) {
            harmonyKeys_.beginAt(takeRun_ != nullptr ? take::kReplayOriginNs : now);
            harmonyTake_ = takeRun_;
        }
        harmonySeconds_ = harmonyKeys_.seconds(now);
    }
    const double dt = harmonySeconds_ - before;
    harmonyDelta_ = dt > 0.0 && dt <= 1.0 ? dt : 0.0;
}

void Engine::publishHarmony(double renderTime) {
    if (harmony_.empty()) {
        return;
    }
    const auto since = [](double now, double dt) { return dt > 0.0 && dt <= 0.25 ? now - dt : now; };
    sonic::HeldNotes keys;
    if (liveSonic_.running()) {
        keys = sonic::heldNotesAt(liveSonic_.notes().track(), harmonySeconds_, since(harmonySeconds_, harmonyDelta_));
    } else if (harmonyKeys_.running()) {
        const bool song = sonic_ != nullptr && !sonic_->notes.empty();
        const sonic::NoteTrack& track = harmonyKeys_.notes().at(harmonySeconds_);
        keys = sonic::heldNotesAt(track, harmonySeconds_, since(harmonySeconds_, harmonyDelta_));
        // notes.*: the keys' while they are played, else the song's, which are on the bus already.
        harmonyKeys_.frameNotes(sonic_ != nullptr ? *sonic_ : liveDefaults_, bus_, harmonySeconds_,
                                !song || keys.any() || harmonyKeysHeld_);
    }
    harmonyKeysHeld_ = keys.any();
    if (keys.any()) {
        harmonyHeld_ = keys;
        harmonyFromKeys_ = true;
    } else {
        const double dt = renderTime - harmonyRender_;
        harmonyHeld_ = sonic_ != nullptr ? sonic::heldNotesAt(sonic_->notes, renderTime, since(renderTime, dt))
                                         : sonic::HeldNotes{};
        harmonyFromKeys_ = harmonyFromKeys_ && !harmonyHeld_.any();
    }
    harmony_.publish(bus_);
    // ADR-3342: what the keys colour is not what the project holds.
    performance_.coloured.clear();
    if (performance_.active() && harmonyFromKeys_) {
        performance_.coloured = harmony_.targets(palette_);
    }
}

void Engine::stepHarmony(double renderTime) {
    if (harmony_.empty()) {
        return;
    }
    const double dt = harmonyFromKeys_ ? harmonyDelta_ : renderTime - harmonyRender_;
    harmony_.step(dt > 0.0 && dt <= 1.0 ? dt : 0.0, harmonyHeld_);
    harmonyRender_ = renderTime;
    palette_.roleColors = harmony_.roleColors();
}

void Engine::replayHarmony(double seconds) {
    if (harmony_.empty()) {
        return;
    }
    if (harmonyKeysHeld_ || (harmonyFromKeys_ && (sonic_ == nullptr || sonic_->notes.empty()))) {
        harmonyRender_ = std::numeric_limits<double>::quiet_NaN(); // played now, wherever the song is
        return;
    }
    harmony_.reset();
    harmonyFromKeys_ = false;
    harmonyRender_ = std::numeric_limits<double>::quiet_NaN();
    const double fps = renderSettings().fps > 0.0 ? renderSettings().fps : 60.0;
    // Every frame before the one the seek lands on, which steps itself.
    const auto frames = static_cast<std::uint64_t>(std::ceil(std::max(seconds, 0.0) * fps - 1e-6));
    if (sonic_ == nullptr || sonic_->notes.empty() || frames == 0) {
        return;
    }
    std::map<const params::IParameter*, std::vector<const params::Track*>> automation;
    bool beats = false;
    for (const params::Track& track : timeline_.tracks()) {
        if (timeline_.enabled && track.enabled && track.param != nullptr && track.target.starts_with("harmony/")) {
            automation[track.param].push_back(&track);
            beats = beats || track.timeBase == params::TimeBase::Beats;
        }
    }
    std::optional<ReplaySignals> probe;
    if (beats) {
        probe.emplace(*this);
        probe->begin(isPlaying(), durationSeconds());
        probe->withoutRoutes();
        probe->reset();
    }
    params::TimelineClock clock;
    // ADR-3392: a control that a look picker chooses is a function of the song too, and wins over the timeline.
    const bool picked = lookPickers_.writes("harmony/") && lookFrame(seconds, 0.0, false).song;
    const params::HarmonyPalette::ReadControl read = [&](const params::Parameter<float>& p) {
        if (picked && lookPickers_.writes(p.path())) {
            return p.value();
        }
        float value = p.base();
        if (const auto it = automation.find(&p); it != automation.end()) {
            for (const params::Track* track : it->second) {
                value = params::applyTrackMode(track->mode, value, track->evaluate(clock.at(track->timeBase))[0]);
            }
        }
        return value;
    };
    const std::uint64_t first = firstReplayed(frames, fps);
    core::replayBegins(replayControl_, frames - first);
    for (std::uint64_t k = first; k < frames && core::replayProceeds(replayControl_); ++k) {
        const double now = static_cast<double>(k) / fps;
        clock.seconds = now;
        if (probe) {
            probe->build(now, k == 0 ? 0.0 : 1.0 / fps);
            clock.beats = probe->state().haveClockBeats ? meter().beats(probe->state().clockBeats) : 0.0;
        }
        if (picked) {
            lookPickers_.showSongAt(lookFrame(now, 0.0, false));
            lookPickers_.apply(params_, shaderLayers_, "harmony/");
        }
        const double dt = k == first ? 0.0 : 1.0 / fps;
        harmony_.step(dt, sonic::heldNotesAt(sonic_->notes, now, now - dt), read);
        harmonyRender_ = now;
    }
}

void Engine::clearHarmony() {
    if (!harmony_.empty()) {
        harmony_.detach(params_);
    }
    harmony_ = params::HarmonyPalette{};
    harmony_.publish(bus_); // nothing of it stays on the bus
    palette_.roleColors.clear();
    harmonyReported_ = 0;
    harmonyFromKeys_ = harmonyKeysHeld_ = false;
    harmonyHeld_ = {};
    harmonyRender_ = std::numeric_limits<double>::quiet_NaN();
}

nlohmann::json Engine::harmonyBlockJson() const { return harmony_.empty() ? nlohmann::json() : harmony_.toJson(); }

Result<void> Engine::applyHarmonyBlock(const nlohmann::json& value) {
    if (value == harmonyBlockJson()) {
        return {};
    }
    params::HarmonyPalette next;
    if (!value.is_null()) {
        auto parsed = params::HarmonyPalette::fromJson(value);
        if (!parsed) {
            return std::unexpected(parsed.error());
        }
        next = std::move(*parsed);
        next.continueFrom(harmony_.state());
    }
    pinParameterOrigins();
    if (!harmony_.empty()) {
        harmony_.detach(params_);
    }
    harmony_ = std::move(next);
    harmonyReported_ = 0;
    palette_.roleColors.clear();
    if (!harmony_.empty()) {
        harmony_.attach(params_);
        harmony_.publish(bus_);
    } else {
        params::HarmonyPalette{}.publish(bus_); // nothing of it stays on the bus
    }
    rebind();
    return {};
}

void Engine::updateAudioHistory(bool newFrame) {
    // ADR-1361: every reader of the history (spectrum and onset fields, the GPU ring, THE ASTRAL FORGE's conductors)
    // hears it through the performer's Response controls, as the routes hear `response.*`. The identity at neutral.
    syncResponseControls();
    spatial::AudioResponse heard;
    heard.hitSensitivity = sonic::hitSensitivity(responseControls_);
    heard.levelSensitivity = sonic::levelSensitivity(responseControls_);
    heard.attack = responseControls_.attack;
    heard.release = responseControls_.release;
    if (track_ && !track_->empty()) {
        // The whole track: a pure function of the transport second, so a seek is exact (ADR-1116). ADR-1631: its
        // spectrogram and onset rows from the stems `feeds.history` names, else the mix's; rebuilt when the mix, the
        // stems or the feeds change.
        if (!audioHistory_ || audioHistoryRevision_ != audioRevision_ || audioHistoryFeeds_ != feedsRevision_ ||
            liveAudioFeed_) {
            const auto from = [&](const std::string& key) {
                analysis::HistoryFrom h;
                if (const StemState* stem = key.empty() ? nullptr : feedStem(key); stem != nullptr && stem->track) {
                    h.track = stem->track.get();
                    h.offsetSeconds = stem->source.offsetSeconds;
                }
                return h;
            };
            const analysis::HistoryFrom spectrum = from(feeds_.spectrumSource());
            const analysis::HistoryFrom onsets = from(feeds_.onsetsSource());
            const auto started = std::chrono::steady_clock::now();
            audioHistory_ = std::make_shared<spatial::AudioHistory>(analysis::buildAudioHistory(*track_, spectrum, onsets));
            log::info("audio history: spectrum from {}, onsets from {}: {} rows, low/mid/high/beat onsets "
                      "{}/{}/{}/{} ({:.0f} ms, {:.1f} MB)",
                      spectrum.track ? audio::feedValue(feeds_.spectrumSource()) : std::string("the mix"),
                      onsets.track ? audio::feedValue(feeds_.onsetsSource()) : std::string("the mix"),
                      audioHistory_->rowCount(), audioHistory_->onsets(spatial::OnsetSource::Low).size(),
                      audioHistory_->onsets(spatial::OnsetSource::Mid).size(),
                      audioHistory_->onsets(spatial::OnsetSource::High).size(),
                      audioHistory_->onsets(spatial::OnsetSource::Beat).size(),
                      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count(),
                      static_cast<double>(audioHistory_->bytes()) / 1e6);
            audioHistoryRevision_ = audioRevision_;
            audioHistoryFeeds_ = feedsRevision_;
            liveAudioFeed_.reset();
        }
        audioHistory_->setResponse(heard);
        return;
    }
    if (mode_ == EngineMode::Live && runner_) {
        // ADR-1631: live, the rows and onsets of the input sources the history feeds name (by key or role), else the
        // mix's. An inactive source gives silent rows and no onsets; the clock is the mix's either way.
        const int spectrumSource = input_ ? liveSourceIndex(feeds_.spectrumSource()) : -1;
        const int onsetsSource = input_ ? liveSourceIndex(feeds_.onsetsSource()) : -1;
        const std::pair<int, int> sources{spectrumSource, onsetsSource};
        if (!liveAudioFeed_ || sources != liveHistorySources_) {
            liveAudioFeed_ = std::make_unique<analysis::LiveAudioHistoryFeed>(analyzerConfig_);
            liveHistorySources_ = sources;
            liveHistoryPending_ = {};
        }
        if (newFrame) {
            const analysis::AnalysisFrame& f = clock_.latest;
            if (spectrumSource < 0 && onsetsSource < 0) {
                liveAudioFeed_->push(f);
            } else if (!f.spectrum.empty()) {
                std::array<float, spatial::kAudioBins> row{};
                if (spectrumSource < 0) {
                    analysis::foldSpectrum(f, analyzerConfig_, row);
                } else if (static_cast<std::size_t>(spectrumSource) < inputActive_.size() &&
                           inputActive_[static_cast<std::size_t>(spectrumSource)] != 0) {
                    row = liveHistoryRow_;
                }
                std::array<float, spatial::kOnsetSources> onsets{};
                if (onsetsSource < 0) {
                    const std::array<float, 3> mix = analysis::onsetRows(f);
                    onsets = {mix[0], mix[1], mix[2], 0.0f};
                } else {
                    std::copy(liveHistoryPending_.begin(), liveHistoryPending_.end(), onsets.begin());
                    liveHistoryPending_ = {};
                }
                onsets[3] = f.beat ? 1.0f : 0.0f; // the beat row stays the mix's
                liveAudioFeed_->pushRaw(f.timeSeconds, row, onsets);
            }
        }
        audioHistory_ = liveAudioFeed_->history();
        audioHistory_->setResponse(heard);
        return;
    }
    audioHistory_.reset();
    liveAudioFeed_.reset();
}

} // namespace avgen::app
