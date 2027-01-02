#include "app/control_hub.hpp"
#include "app/take_run.hpp"

#include "app/engine.hpp"
#include "control/midi_backend.hpp"
#include "control/midi_source_choice.hpp"
#include "sonic/live.hpp"
#include "app/take_recorder.hpp"
#include "control/midi_rig.hpp"
#include "core/log.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace avgen::app {

namespace {

constexpr std::size_t kBundleChunk = 50; // messages per bundle for "<prefix>/query/all"

std::uint64_t frameNanoseconds(const FrameTime& time) {
    return static_cast<std::uint64_t>(std::max(0.0, time.renderTime) * 1e9);
}

std::uint64_t steadyNs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

// A live control's write: the parameter's base, or the performance layer while an agent works (ADR-3342).
// Component -1: every component.
void writeComponents(Engine& engine, params::IParameter& p, int component, float value) {
    for (std::size_t c = 0; c < p.componentCount(); ++c) {
        if (component >= 0 && static_cast<std::size_t>(component) != c) {
            continue;
        }
        if (engine.playingApart()) {
            engine.performance().write(p, c, value);
        } else {
            p.setBaseComponent(c, value);
        }
    }
}

// ADR-1700: the mapper's destinations on the engine: parameter bases by path (found per write, never a cached pointer,
// so a scene load that clears the parameter set cannot leave a mapping holding a dangling one) and the control source.
//
// The control source is looked up once per frame, not per write: `Engine::controlSource()` re-declares every channel
// of the map each time it is called (ensureControlSource), which measured 16 us a message under a CC flood -- 7.7 ms of a
// 33 ms frame at four devices x 3,000 messages a second. Once per frame it is nothing.
class EngineTargets final : public control::MidiTargets {
public:
    EngineTargets(Engine& engine, const control::ControlMap& map, ControlHub& hub)
        : engine_(engine), map_(map), control_(engine.controlSource()), hub_(hub) {}
    std::optional<float> parameter(const std::string& path, int component) override {
        const params::IParameter* p = engine_.params().find(path);
        const std::size_t c = component < 0 ? 0 : static_cast<std::size_t>(component);
        if (p == nullptr || c >= p->componentCount()) {
            return std::nullopt;
        }
        return engine_.playingApart() ? engine_.performance().read(*p, c) : p->baseComponent(c);
    }
    void setParameter(const std::string& path, int component, float value) override {
        params::IParameter* p = engine_.params().find(path);
        if (p == nullptr) {
            return;
        }
        writeComponents(engine_, *p, component, value);
    }
    float signal(const std::string& name) override { return control_.value(name); }
    bool signalHasRest(const std::string& name) override { return map_.restFor(name) != nullptr; }
    void setSignal(const std::string& name, float value) override { control_.set(name, value); }
    void keyDown(const std::string& path) override {
        if (const params::IParameter* p = engine_.params().find(path); p != nullptr) {
            if (engine_.playingApart()) {
                engine_.performance().keyDown(*p);
            } else {
                engine_.keyWrites().keyDown(*p);
            }
        }
    }
    void keyWrote(const std::string& path, int component) override {
        if (engine_.playingApart() || !engine_.keyWrites().holdsKeys()) {
            return; // every mapped write comes through here
        }
        if (const params::IParameter* p = engine_.params().find(path); p != nullptr) {
            engine_.keyWrites().keyWrote(*p, component);
        }
    }
    void releaseParameter(const std::string& path, int component, float value) override {
        params::IParameter* p = engine_.params().find(path);
        if (p == nullptr) {
            return;
        }
        if (engine_.playingApart()) {
            engine_.performance().keyUp(path); // the key is let go: what it played goes, the project was never touched
            return;
        }
        params::RunWrites& keys = engine_.keyWrites();
        for (std::size_t c = 0; c < p->componentCount(); ++c) {
            if ((component < 0 || static_cast<std::size_t>(component) == c) && !keys.keyTaken(*p, c)) {
                p->setBaseComponent(c, value);
                keys.keyWrote(*p, static_cast<int>(c));
            }
        }
    }
    void keyUp(const std::string& path) override {
        engine_.performance().keyUp(path);
        engine_.keyWrites().keyUp(path);
    }
    void pulseSignal(const std::string& name, float strength) override { control_.pulse(name, strength); }
    void action(control::MidiAction a) override;

private:
    Engine& engine_;
    const control::ControlMap& map_;
    signals::ControlSource& control_;
    ControlHub& hub_;
};

} // namespace

// ADR-1705: the hub's private queue, reached through a friend.
class HubTargets {
public:
    static void queue(ControlHub& hub, control::MidiAction a) { hub.queueAction(a); }
};

namespace {
void EngineTargets::action(control::MidiAction a) {
    if (a == control::MidiAction::TapTempo || a == control::MidiAction::BeatOne) {
        if (engine_.takeRun() != nullptr) {
            return; // a take carries its own tempo and beat
        }
        if (a == control::MidiAction::BeatOne) {
            engine_.beatOneNow(); // writes nothing, so it is not held back (ADR-3342)
        } else if (engine_.playingApart()) {
            engine_.noteHeldBack(); // a tap writes the project's tempo
        } else {
            engine_.tapTempo();
        }
        return;
    }
    if (engine_.playingApart()) {
        engine_.noteHeldBack(); // ADR-3342: transport and scene steps change what the agent is working on
        return;
    }
    HubTargets::queue(hub_, a);
}
} // namespace

ControlHub::ControlHub()
    : startNs_(steadyNs()) {}

double ControlHub::clockSeconds() const {
    return static_cast<double>(steadyNs() - startNs_) * 1e-9;
}

void ControlHub::setSceneKey(const std::string& key) {
    if (key == sceneKey_) {
        return;
    }
    sceneKey_ = key;
    rebuildPending_ = true;
    freshRebuild_ = true;
}

void ControlHub::setDisabledDevices(std::vector<std::string> ids) {
    disabledDevices_ = std::move(ids);
    const std::vector<bool> before = deviceDisabled_;
    deviceGeneration_ = ~0ull; // re-derive the per-slot flags
    syncDevices();
    for (std::size_t i = 0; i < deviceDisabled_.size(); ++i) {
        if (deviceDisabled_[i] && (i >= before.size() || !before[i])) {
            switchedOff_.push_back(static_cast<std::uint16_t>(i)); // ADR-3419: its note-offs will be ignored
        }
    }
}

void ControlHub::setMidiBackend(const control::MidiInput::BackendFactory& factory) {
    midi_.setBackend(factory);
    applyIo();
}

ControlHub::Heard ControlHub::heard(const std::string& chosen) const {
    std::vector<std::string> connected;
    for (const auto& d : devices_) {
        if (d.connected) {
            connected.push_back(d.name);
        }
    }
    const std::string listenTo =
        control::chooseMidiSources(chosen, connected, midiFilterIsStrict(chosen)).listenTo;
    Heard out;
    double newest = -1.0;
    const double now = clockSeconds();
    for (std::size_t i = 0; i < devices_.size() && i < activity_.size(); ++i) {
        if (!control::detail::midiFilterMatches(listenTo, devices_[i].name)) {
            continue;
        }
        const DeviceActivity& a = activity_[i];
        out.receiving = out.receiving || (a.heardSeconds >= 0.0 && now - a.heardSeconds < sonic::LiveSonic::kReceivingSeconds);
        out.notes += a.notes;
        if (a.noteSeconds > newest) {
            newest = a.noteSeconds;
            out.lastKey = a.lastKey;
            out.lastVelocity = a.lastVelocity;
            out.lastChannel = a.lastChannel;
        }
    }
    return out;
}

std::string ControlHub::chosenMidiFilter(bool live, const std::string* saved) const {
    if (!live && !showMidi_ && saved != nullptr && !run_.midi) {
        return *saved;
    }
    return midiFilter();
}

void ControlHub::setRunAsk(RunAsk ask) {
    run_ = std::move(ask);
    applyIo();
}

void ControlHub::chooseMidi(std::string filter) {
    run_.midi.reset();
    showMidi_.reset();
    machineMidi_.reset();
    map_.midiEnabled = true;
    map_.midiFilter = std::move(filter);
    applyIo();
}

void ControlHub::chooseMidiOn(bool on) {
    run_.midi.reset();
    showMidi_.reset();
    machineMidi_.reset();
    map_.midiEnabled = on;
    applyIo();
}

void ControlHub::chooseOscOn(bool on) {
    run_.osc = false;
    map_.oscEnabled = on;
    applyIo();
}

void ControlHub::chooseOscPort(std::uint16_t port) {
    run_.oscPort.reset();
    map_.oscPort = port;
    applyIo();
}

void ControlHub::setShowMidi(std::optional<std::string> filter) { listenInstead(showMidi_, std::move(filter)); }

void ControlHub::setMachineMidi(std::optional<std::string> filter) { listenInstead(machineMidi_, std::move(filter)); }

void ControlHub::listenInstead(std::optional<std::string>& slot, std::optional<std::string> filter) {
    if (slot == filter) {
        return;
    }
    const std::string before = midiFilter();
    slot = std::move(filter);
    // Reopened only where the device listened to changes: a reopen lets go of every held key.
    if (liveMidi_ && systemMidi_ && control::hasMidiBackend() && (midiFilter() != before || midi_.isOpen() != midiWanted())) {
        if (midiWanted()) {
            openMidi();
        } else {
            midi_.close();
        }
    }
}

void ControlHub::openMidi() {
    midi_.close();
    midiError_.clear();
    const bool strict = midiFilterIsStrict(midiFilter());
    midiOpenFilter_ = midiFilter();
    auto r = midiOpener_(midi_, midiOpenFilter_);
    if (!r && !strict && control::chooseMidiSources(midiOpenFilter_, {}).chosenAbsent) {
        midiOpenFilter_ = "*"; // ADR-3419
        r = midiOpener_(midi_, midiOpenFilter_);
        if (r) {
            log::info("midi: '{}' is not connected; listening to all inputs", midiFilter());
        }
    }
    if (!r) {
        midiError_ = r.error().message;
        log::warn("midi: {}", midiError_);
    } else {
        log::info("midi: {} source(s) connected", midi_.connectedSources().size());
    }
}

// ADR-3419: the chosen device arriving or leaving reopens the input. close() queues a DeviceRemoved for every source
// behind its last messages, so nothing held on the old set stays held.
void ControlHub::followChosenMidi() {
    const std::uint64_t generation = midi_.deviceGeneration();
    if (generation == followedGeneration_) {
        return;
    }
    followedGeneration_ = generation;
    if (!midi_.isOpen()) {
        return;
    }
    const auto want =
        control::chooseMidiSources(midiFilter(), midi_.connectedSources(), midiFilterIsStrict(midiFilter()));
    if (want.listenTo == midiOpenFilter_) {
        return;
    }
    openMidi();
    // Looked at again on the next frame (a device may have come meanwhile), unless the chosen one would not open.
    followedGeneration_ = midiOpenFilter_ == want.listenTo ? generation : midi_.deviceGeneration();
}

bool ControlHub::deviceEnabled(std::uint16_t slot) const {
    return slot >= deviceDisabled_.size() || !deviceDisabled_[slot];
}

void ControlHub::setClockDevice(std::string id) {
    if (id == clockDevice_) {
        return;
    }
    clockDevice_ = std::move(id);
    clockSlot_.reset();
    clock_.reset(); // another device's ticks are another song
}

bool ControlHub::followsClock(const control::MidiMessage& message, bool replayed) {
    const std::string& wanted = replayed ? replayClockDevice_ : clockDevice_;
    if (!wanted.empty()) {
        return message.device < devices_.size() && devices_[message.device].id == wanted;
    }
    constexpr auto kHoldNs = static_cast<std::uint64_t>(control::MidiClockTracker::kPresenceSeconds * 1e9);
    if (clockSlot_ && *clockSlot_ != message.device && frameNs_ - clockSeenNs_ <= kHoldNs) {
        return false;
    }
    if (message.kind == control::MidiKind::Clock) {
        clockSlot_ = message.device;
        clockSeenNs_ = frameNs_;
    }
    return true;
}

void ControlHub::injectMidiRemoval(const std::string& source) {
    midi_.injectRemoval(source);
}

void ControlHub::syncDevices() {
    const std::uint64_t generation = midi_.deviceGeneration();
    if (generation == deviceGeneration_) {
        return;
    }
    deviceGeneration_ = generation;
    devices_ = midi_.devices();
    activity_.resize(devices_.size());
    deviceDisabled_.assign(devices_.size(), false);
    for (std::size_t i = 0; i < devices_.size(); ++i) {
        deviceDisabled_[i] = std::find(disabledDevices_.begin(), disabledDevices_.end(), devices_[i].id) !=
                             disabledDevices_.end();
    }
    mapper_.setDevices(devices_);
}

void ControlHub::releaseGates(Engine& engine) {
    EngineTargets targets(engine, activeMap(), *this);
    mapper_.releaseAll(targets);
}

void ControlHub::latchToggles(Engine& engine, const std::vector<std::string>& ids) {
    EngineTargets targets(engine, activeMap(), *this);
    setSceneKey(engine.midiSceneKey()); // or the first frame rebuilds afresh and drops them
    if (rebuildPending_) {
        rebuildMappings(targets);
    }
    for (const std::string& id : ids) {
        mapper_.latchToggle(id);
    }
}

void ControlHub::noteRigChange() {
    std::string fingerprint = control::midiRigFingerprint(map_.midiRig);
    if (fingerprint != rigFingerprint_) {
        rigFingerprint_ = std::move(fingerprint);
        ++rigRevision_;
    }
}

void ControlHub::setRig(std::vector<control::MidiBinding> rig) {
    for (auto& b : rig) {
        b.scope = control::MidiScope::Rig;
    }
    map_.midiRig = std::move(rig);
    rigFingerprint_ = control::midiRigFingerprint(map_.midiRig); // what was loaded is what is saved: no revision
    rebuildPending_ = true;
    freshRebuild_ = true;
}

void ControlHub::queueAction(control::MidiAction a) {
    ++actionsFired_;
    switch (a) {
    case control::MidiAction::None: break;
    case control::MidiAction::TransportPlay: ++pendingPlayToggles_; break;
    case control::MidiAction::TransportReturnToStart: pendingReturnToStart_ = true; break;
    case control::MidiAction::LiveNextScene: ++liveSceneSteps_; break;
    case control::MidiAction::LivePreviousScene: --liveSceneSteps_; break;
    case control::MidiAction::TapTempo:
    case control::MidiAction::BeatOne: break; // done as they arrive: their time is the point
    case control::MidiAction::RecordToggle: ++recordToggles_; break;
    }
}

// After the frame's messages: the transport actions as the keyboard does them (Space, Return). Two presses in one
// frame toggle twice.
void ControlHub::performActions(Engine& engine) {
    if (pendingReturnToStart_) {
        pendingReturnToStart_ = false;
        engine.seekSeconds(engine.transport().playStartSeconds());
    }
    for (; pendingPlayToggles_ > 0; --pendingPlayToggles_) {
        engine.togglePlay();
    }
    for (const control::MidiMessage& m : pendingTransport_) {
        using K = control::MidiKind;
        if (m.kind == K::Stop) {
            engine.pause(); // where it is: Continue goes on from there
            continue;
        }
        if (m.kind == K::SongPosition) {
            // Four sixteenths to a beat, at the sender's tempo (its song position is in its own beats).
            const double bpm = clock_.hasTempo() ? clock_.bpm() : engine.resolvedTempo().second;
            if (bpm > 0.0) {
                engine.seekSeconds(static_cast<double>(m.value14) / 4.0 * 60.0 / bpm);
            }
            continue;
        }
        if (m.kind == K::Start) {
            engine.seekSeconds(engine.transport().playStartSeconds());
        }
        if (auto r = engine.play(); !r) {
            log::warn("play: {}", r.error().message);
        }
    }
    pendingTransport_.clear();
}

void ControlHub::rebuildMappings(control::MidiTargets& targets) {
    noteRigChange(); // an edit may have changed the rig, which the app then saves (on rebuild only, never per frame)
    mapper_.rebuild(activeMap(), sceneKey_, targets, !freshRebuild_);
    mapper_.setDevices(devices_);
    rebuildPending_ = false;
    freshRebuild_ = false;
}
ControlHub::~ControlHub() { closeAll(); }

void ControlHub::setPlayingMap(std::optional<control::ControlMap> map) {
    if (map) {
        map->midiRig = map_.midiRig;
    }
    playing_ = std::move(map);
    freshRebuild_ = true;
    rebuildPending_ = true;
}

void ControlHub::setMap(control::ControlMap map) {
    map.midiRig = std::move(map_.midiRig); // ADR-1705: the rig is the performer's, not the project's
    map_ = std::move(map);
    rebuildPending_ = true; // ADR-1700: a new map starts fresh (held gates released on the next update)
    freshRebuild_ = true;
    nrpn_.reset();
    applyIo();
}

void ControlHub::setLiveIo(bool enabled) {
    liveOsc_ = enabled;
    liveMidi_ = enabled;
    applyIo();
}

// A no-op when nothing changes: applyIo reopens MIDI input every time it runs, and a device reconnect at start-up for a
// switch that was already set is churn a performer can see in the monitor.
void ControlHub::setLiveOsc(bool enabled) {
    if (enabled == liveOsc_ && ioApplied_) {
        return;
    }
    liveOsc_ = enabled;
    applyIo();
}

void ControlHub::setSystemMidi(bool enabled) {
    if (enabled == systemMidi_) {
        return;
    }
    systemMidi_ = enabled;
    if (ioApplied_) {
        applyIo();
    }
}

void ControlHub::setLiveMidi(bool enabled) {
    if (enabled == liveMidi_ && ioApplied_) {
        return;
    }
    liveMidi_ = enabled;
    applyIo();
}

Result<void> ControlHub::setOscBind(const std::string& address) {
    if (!control::isIpv4Address(address)) {
        return fail("OSC bind address '{}' is not an IPv4 address (127.0.0.1 = this machine only, 0.0.0.0 = every "
                    "interface)",
                    address);
    }
    oscBind_ = address;
    if (osc_.isOpen()) {
        osc_.close(); // reopened on the new interface below
    }
    applyIo();
    return {};
}

void ControlHub::applyIo() {
    // OSC -- ADR-2133: only on a hub that was asked to listen, and on the machine's bind address, never the map's.
    if (liveOsc_ && oscWanted()) {
        if (!osc_.isOpen() || osc_.port() != oscPort()) {
            osc_.close();
            if (auto r = osc_.open(oscPort(), oscBind_); !r) {
                oscError_ = r.error().message;
                log::warn("osc: {}", oscError_);
            } else {
                oscError_.clear();
                log::info("osc: listening on {}:{} (prefix '{}')", osc_.boundAddress(), osc_.port(), map_.oscPrefix);
                if (!control::isLoopbackAddress(osc_.boundAddress())) {
                    log::warn("osc: listening on {}:{} is reachable from other machines, and anyone who can reach it can "
                              "set any parameter by path (no authentication). Use it only on a network you trust; "
                              "without --osc-bind OSC listens on 127.0.0.1",
                              osc_.boundAddress(), osc_.port());
                }
            }
        }
    } else {
        osc_.close();
        oscError_.clear();
    }
    // OSC feedback sender (host may be empty: replies go to the sender only).
    if (!liveOsc_) {
        feedback_.close();
        feedbackTarget_.clear();
        feedbackError_.clear();
        reply_.close();
        replyTarget_.clear();
    } else if (!map_.feedbackHost.empty() && (map_.feedbackEnabled || !sendsOnlyWhenOn_)) {
        const std::string target = map_.feedbackHost + ":" + std::to_string(map_.feedbackPort);
        if (!feedback_.isOpen() || feedbackTarget_ != target) {
            feedback_.close();
            if (auto r = feedback_.open(map_.feedbackHost, map_.feedbackPort); !r) {
                feedbackError_ = r.error().message;
                feedbackTarget_.clear();
                log::warn("osc feedback: {}", feedbackError_);
            } else {
                feedbackError_.clear();
                feedbackTarget_ = target;
                log::info("osc feedback: sending to {}", target);
            }
        }
    } else {
        feedback_.close();
        feedbackTarget_.clear();
        feedbackError_.clear();
    }
    feedbackCache_.clear(); // re-prime: nothing is pushed until a value changes from here on
    // MIDI -- ADR-2133: likewise only on a hub that was asked to.
    if (!liveMidi_ || !systemMidi_) {
        midi_.close();
        midiError_.clear();
    } else if (midiWanted() && control::hasMidiBackend()) {
        openMidi();
    } else {
        midi_.close();
        midiError_ = midiWanted() ? "no MIDI backend on this platform" : "";
    }
    ioApplied_ = true;
}

void ControlHub::closeAll() {
    osc_.close();
    midi_.close();
    feedback_.close();
    feedbackTarget_.clear();
    reply_.close();
    replyTarget_.clear();
}

void ControlHub::injectMidi(std::span<const std::uint8_t> bytes, const std::string& source) {
    midi_.inject(bytes, source);
}

void ControlHub::injectOsc(control::OscMessage message) {
    injectedOsc_.push_back(std::move(message));
}

std::size_t ControlHub::update(Engine& engine, const FrameTime& time) {
    frameNs_ = frameNanoseconds(time);
    std::size_t count = 0;
    EngineTargets targets(engine, activeMap(), *this);
    if (engine.takeRun() == nullptr) {
        followChosenMidi(); // ADR-3419 (a take has its own device table)
    }
    syncDevices();
    if (rebuildPending_) {
        rebuildMappings(targets);
    }
    mapper_.beginFrame(targets);
    midiScratch_.clear();
    drainScratch_.clear();
    // ADR-3419: a device just switched off is let go as one unplugged is: its note-offs will be ignored.
    for (const std::uint16_t slot : switchedOff_) {
        control::MidiMessage gone{};
        gone.kind = control::MidiKind::DeviceRemoved;
        gone.device = slot;
        midiScratch_.push_back(gone);
    }
    switchedOff_.clear();
    midi_.drain(drainScratch_);
    midiScratch_.insert(midiScratch_.end(), drainScratch_.begin(), drainScratch_.end());
    syncDevices(); // a device that connected while those were queued (its slot is in them)
    const TakeRun* take = engine.takeRun();
    double now = clockSeconds();
    if (take != nullptr) {
        // ADR-3337: what is played now is thrown away; the frame's messages are the take's, on the take's clock.
        midiScratch_ = take->midi;
        now = static_cast<double>(take->nanos) * 1e-9;
    }
    for (const auto& m : midiScratch_) {
        if (take == nullptr) {
            if (m.kind == control::MidiKind::ControlChange && m.data1 == 64) {
                if (m.data2 >= 64) {
                    pedals_.insert({m.device, m.channel});
                } else {
                    pedals_.erase({m.device, m.channel});
                }
            } else if (m.kind == control::MidiKind::DeviceRemoved) {
                std::erase_if(pedals_, [&](const auto& p) {
                    return m.device == control::kAllMidiDevices || p.first == m.device;
                });
            }
            const bool counts = deviceEnabled(m.device) || m.kind == control::MidiKind::DeviceRemoved;
            if (counts) {
                noteHeld(m);
            }
            if (engine.takeRecorder() != nullptr && counts) {
                engine.takeRecorder()->midi(m); // as drained, before any decoding (ADR-3335)
            }
        }
        applyMidiWith(engine, m, targets, now);
        ++count;
    }
    mapper_.advance(time.deltaTime, targets); // smoothing, this frame
    if (take != nullptr) {
        // A recorded button starts no show and switches no scene.
        pendingPlayToggles_ = 0;
        pendingReturnToStart_ = false;
        liveSceneSteps_ = 0;
        recordToggles_ = 0;
        programChange_.reset();
    }
    performActions(engine); // ADR-1705
    clock_.advance(frameNs_);
    oscScratch_.clear();
    osc_.drain(oscScratch_);
    for (auto& m : injectedOsc_) {
        oscScratch_.push_back(std::move(m));
    }
    injectedOsc_.clear();
    if (take != nullptr) {
        oscScratch_ = take->osc;
    }
    for (const auto& m : oscScratch_) {
        if (take == nullptr && engine.takeRecorder() != nullptr) {
            engine.takeRecorder()->osc(m);
        }
        applyOsc(engine, m);
        ++count;
    }
    if (take == nullptr) {
        pushFeedback(engine);
    }
    oscWritten_.clear();
    if (engine.takeRecorder() != nullptr) {
        engine.takeRecorder()->frame();
    }
    return count;
}

void ControlHub::noteHeld(const control::MidiMessage& m) {
    using Kind = control::MidiKind;
    const auto key = [&](Kind kind, std::uint8_t number) {
        return (std::uint64_t{m.device} << 24) | (std::uint64_t{static_cast<std::uint8_t>(kind)} << 16) |
               (std::uint64_t{m.channel} << 8) | number;
    };
    const auto keep = [&](std::uint64_t at, bool away) {
        if (away) {
            held_.insert_or_assign(at, m);
        } else {
            held_.erase(at);
        }
    };
    switch (m.kind) {
    case Kind::NoteOn:
    case Kind::NoteOff: {
        const std::uint64_t at = key(Kind::NoteOn, m.data1);
        sustained_.erase(at);
        if (const auto down = held_.find(at);
            m.kind == Kind::NoteOff && down != held_.end() && pedals_.contains({m.device, m.channel})) {
            sustained_.insert_or_assign(at, std::make_pair(down->second, m));
        }
        keep(at, m.kind == Kind::NoteOn);
        break;
    }
    case Kind::PitchBend: keep(key(Kind::PitchBend, 0), m.value14 != 8192); break;
    case Kind::ChannelPressure: keep(key(Kind::ChannelPressure, 0), m.data2 != 0); break;
    case Kind::ControlChange:
        if (m.data1 == 1) { // the mod wheel
            keep(key(Kind::ControlChange, 1), m.data2 != 0);
        }
        if (m.data1 == 64 && m.data2 < 64) { // the pedal comes up
            std::erase_if(sustained_, [&](const auto& s) {
                return s.second.first.device == m.device && s.second.first.channel == m.channel;
            });
        }
        break;
    case Kind::DeviceRemoved:
        std::erase_if(held_, [&](const auto& h) {
            return m.device == control::kAllMidiDevices || h.second.device == m.device;
        });
        std::erase_if(sustained_, [&](const auto& s) {
            return m.device == control::kAllMidiDevices || s.second.first.device == m.device;
        });
        break;
    default: break;
    }
}

void ControlHub::applyTarget(Engine& engine, const control::BindingTarget& target, const control::Match& match) {
    if (!target.signal.empty()) {
        if (match.event) {
            engine.controlSource().pulse(target.signal, match.value);
        } else {
            engine.controlSource().set(target.signal, match.value);
        }
    }
    if (!target.parameter.empty()) {
        if (auto* p = engine.params().find(target.parameter)) {
            writeComponents(engine, *p, target.component, target.min + (target.max - target.min) * match.value);
        }
    }
}

void ControlHub::applyMidi(Engine& engine, const control::MidiMessage& message) {
    EngineTargets targets(engine, activeMap(), *this);
    syncDevices();
    if (rebuildPending_) {
        rebuildMappings(targets);
    }
    applyMidiWith(engine, message, targets, clockSeconds());
    performActions(engine);
}

void ControlHub::applyMidiWith(Engine& engine, const control::MidiMessage& message, control::MidiTargets& targets,
                               double now) {
    using K = control::MidiKind;
    const bool known = message.device < activity_.size();
    if (message.kind == K::Clock || message.kind == K::Start || message.kind == K::Continue ||
        message.kind == K::Stop || message.kind == K::SongPosition) {
        // Tempo sync: not learnable, not mapped, never unmatched (and its own counter, not the monitor's rows).
        const bool replay = engine.takeRun() != nullptr;
        if ((replay || deviceEnabled(message.device)) && followsClock(message, replay)) {
            clock_.feed(message, frameNs_);
            // ADR-3359: the option of a project that plays a song file. Never on live input, never from a take.
            if (message.kind != K::Clock && !replay && activeMap().midiTransport && !engine.liveTempo()) {
                if (engine.playingApart()) {
                    engine.noteHeldBack(); // ADR-3342
                } else {
                    pendingTransport_.push_back(message);
                }
            }
        }
        ++clockMessages_;
        if (known) {
            ++activity_[message.device].clock;
            activity_[message.device].lastSeconds = now;
        }
        if (monitor_.showClock()) {
            if (engine.takeRun() == nullptr) {
                monitor_.push(message, now, 0, false);
            }
        }
        return;
    }
    if (message.kind == K::DeviceRemoved) {
        if (clockSlot_ && (message.device == control::kAllMidiDevices || message.device == *clockSlot_)) {
            clockSlot_.reset();
        }
        // ADR-1701: its note-offs will never come. Its held gates are released and its NRPN state forgotten.
        if (message.device == control::kAllMidiDevices) {
            nrpn_.reset();
        } else {
            nrpn_.resetDevice(message.device);
        }
        mapper_.apply(message, targets, now);
        if (engine.liveSonic() || engine.chordHearsKeys()) {
            engine.liveSonicMidi(message); // ADR-3419: the live notes it holds are let go too
        }
        if (engine.takeRun() == nullptr && (message.device == control::kAllMidiDevices || deviceEnabled(message.device))) {
            monitor_.push(message, now, 0, false);
        }
        return;
    }
    if (known) {
        DeviceActivity& a = activity_[message.device];
        ++a.messages;
        a.lastSeconds = now;
        if (message.channel < 16) {
            a.channelSeconds[message.channel] = now;
        }
    }
    if (known && message.device < devices_.size() && control::isPersonPlaying(devices_[message.device], message.kind)) {
        ++personMessages_;
    }
    control::MidiMessage raw = message;
    const std::optional<control::MidiMessage> decoded = nrpn_.feed(raw); // marks raw as an NRPN part when it is one
    if (engine.takeRun() == nullptr && !deviceEnabled(message.device)) {
        // Switched off on this machine: seen (so the person can tell it is sending), never applied.
        if (engine.takeRun() == nullptr) {
            monitor_.push(raw, now, 0, true);
        }
        if (decoded) {
            if (engine.takeRun() == nullptr) {
                monitor_.push(*decoded, now, 0, true);
            }
        }
        ++ignored_;
        return;
    }
    lastMidi_ = raw;
    if (known && engine.takeRun() == nullptr) {
        DeviceActivity& a = activity_[message.device];
        a.heardSeconds = now;
        if (raw.kind == K::NoteOn && raw.data2 > 0) {
            ++a.notes;
            a.noteSeconds = now;
            a.lastKey = raw.data1;
            a.lastVelocity = static_cast<float>(raw.data2) / 127.0f;
            a.lastChannel = raw.channel;
        }
    }
    const bool replayed = engine.takeRun() != nullptr; // not Learn's, not the monitor's, not this machine's filters
    if (!replayed) {
        learn_.feed(raw);
    }
    // ADR-1025: live Sonic input takes the notes (and the sustain pedal) into its note model. Mappings still see every
    // message, so a project can also map a key or a CC as it always could.
    bool matched = engine.liveSonic() && engine.liveSonicMidi(raw);
    if (!engine.liveSonic() && engine.chordHearsKeys()) {
        engine.liveSonicMidi(raw); // ADR-3421: chord.* alone hears it, which is no use of the key to report
    }
    if (engine.liveSonic() && raw.kind == K::ProgramChange) {
        if (engine.playingApart()) {
            engine.noteHeldBack(); // ADR-3342
        } else {
            programChange_ = static_cast<int>(raw.data1); // ADR-1063: the scene switcher
        }
        matched = true;
    }
    const int moved = mapper_.apply(raw, targets, now);
    if (engine.takeRun() == nullptr) {
        monitor_.push(raw, now, static_cast<std::uint16_t>(moved), false);
    }
    matched = matched || moved > 0;
    if (decoded) {
        if (!replayed) {
            learn_.feed(*decoded);
        }
        const int movedDecoded = mapper_.apply(*decoded, targets, now);
        if (engine.takeRun() == nullptr) {
            monitor_.push(*decoded, now, static_cast<std::uint16_t>(movedDecoded), false);
        }
        matched = matched || movedDecoded > 0;
    } else if ((raw.flags & control::kMidiNrpnPart) != 0 && !matched) {
        return; // a parameter select: half of a message, neither applied nor unmatched
    }
    ++(matched ? applied_ : unmatched_);
}

void ControlHub::applyOsc(Engine& engine, const control::OscMessage& message) {
    lastOsc_ = message;
    bool matched = false;
    for (const auto& binding : activeMap().osc) {
        if (auto match = control::matchOsc(binding, message)) {
            applyTarget(engine, binding.target, *match);
            if (!binding.target.parameter.empty()) {
                oscWritten_.insert(binding.target.parameter);
            }
            matched = true;
        }
    }
    if (activeMap().directOsc) {
        if (auto cmd = control::parseDirectOsc(message, activeMap().oscPrefix)) {
            using K = control::DirectCommand::Kind;
            matched = true;
            const bool machine = cmd->kind == K::Play || cmd->kind == K::Pause || cmd->kind == K::Stop ||
                                 cmd->kind == K::Toggle || cmd->kind == K::Seek || cmd->kind == K::Query ||
                                 cmd->kind == K::QueryAll || cmd->kind == K::QueryPresets;
            if (machine && engine.takeRun() != nullptr) {
                ++applied_; // the take's transport lines move the transport, and a replay answers nobody
                return;
            }
            // ADR-3342: while an agent works, what changes the project or moves the transport waits.
            const bool waits = engine.playingApart() &&
                               (cmd->kind == K::PresetRecall || cmd->kind == K::PresetMorph || cmd->kind == K::StateGo ||
                                cmd->kind == K::ControlReset || cmd->kind == K::Play || cmd->kind == K::Pause ||
                                cmd->kind == K::Stop || cmd->kind == K::Toggle || cmd->kind == K::Seek);
            if (waits) {
                engine.noteHeldBack();
                ++applied_;
                return;
            }
            switch (cmd->kind) {
            case K::SetParameter:
                if (auto* p = engine.params().find(cmd->path)) {
                    const std::size_t n = std::min(p->componentCount(), cmd->values.size());
                    for (std::size_t c = 0; c < n; ++c) {
                        writeComponents(engine, *p, static_cast<int>(c), cmd->values[c]);
                    }
                    if (cmd->values.size() == 1) {
                        for (std::size_t c = 1; c < p->componentCount(); ++c) {
                            writeComponents(engine, *p, static_cast<int>(c), cmd->values[0]);
                        }
                    }
                    oscWritten_.insert(p->path());
                } else {
                    matched = false;
                }
                break;
            case K::SetSignal:
                engine.controlSource().set(cmd->path, cmd->values.front());
                break;
            case K::Pulse:
                engine.controlSource().pulse(cmd->path, cmd->values.front());
                break;
            case K::PresetRecall:
                matched = engine.recallPreset(cmd->path);
                break;
            case K::PresetMorph:
                engine.morphPresets(cmd->path, cmd->second, std::clamp(cmd->values.front(), 0.0f, 1.0f));
                break;
            case K::ControlReset: // ADR-1612
                engine.controlSource().resetToRest();
                matched = true;
                break;
            case K::StateGo:
                matched = engine.goToState(cmd->path, !cmd->values.empty() && cmd->values.front() > 0.5f);
                break;
            case K::Play:
                if (auto r = engine.play(); !r) {
                    log::warn("osc transport/play: {}", r.error().message);
                }
                break;
            case K::Pause: engine.pause(); break;
            case K::Stop: engine.stop(); break;
            case K::Toggle: engine.togglePlay(); break;
            case K::Seek: engine.seekSeconds(static_cast<double>(std::max(0.0f, cmd->values.front()))); break;
            case K::Query:
                if (engine.params().find(cmd->path) != nullptr) {
                    replyParameter(engine, message, cmd->path);
                } else {
                    matched = false;
                }
                break;
            case K::QueryAll: replyAll(engine, message); break;
            case K::QueryPresets: replyPresets(engine, message); break;
            }
        }
    }
    ++(matched ? applied_ : unmatched_);
}

// ---- query replies and feedback ----------------------------------------------------------------

control::OscSender* ControlHub::replySender(const control::OscMessage& request) {
    if (feedback_.isOpen()) {
        return &feedback_;
    }
    if (request.sender.empty()) {
        return nullptr;
    }
    if (!reply_.isOpen() || replyTarget_ != request.sender) {
        std::string host;
        std::uint16_t port = 0;
        if (!control::splitHostPort(request.sender, host, port)) {
            return nullptr;
        }
        reply_.close();
        if (auto r = reply_.open(host, port); !r) {
            log::warn("osc reply to {}: {}", request.sender, r.error().message);
            replyTarget_.clear();
            return nullptr;
        }
        replyTarget_ = request.sender;
    }
    return &reply_;
}

control::OscMessage ControlHub::parameterMessage(const params::IParameter& parameter) const {
    control::OscMessage m;
    m.address = control::parameterAddress(map_.oscPrefix, parameter.path());
    const std::size_t n = parameter.componentCount();
    m.args.reserve(n);
    for (std::size_t c = 0; c < n; ++c) {
        m.args.emplace_back(parameter.baseComponent(c));
    }
    return m;
}

void ControlHub::sendMessages(control::OscSender& sender, std::vector<control::OscMessage>& messages) {
    if (messages.empty()) {
        return;
    }
    if (messages.size() == 1) {
        if (auto r = sender.send(messages.front()); !r) {
            log::warn("osc send: {}", r.error().message);
            return;
        }
        ++feedbackSent_;
        return;
    }
    for (std::size_t start = 0; start < messages.size(); start += kBundleChunk) {
        const std::size_t count = std::min(kBundleChunk, messages.size() - start);
        const std::span<const control::OscMessage> chunk(messages.data() + start, count);
        if (auto r = sender.sendBundle(chunk); !r) {
            log::warn("osc send bundle: {}", r.error().message);
            return;
        }
        feedbackSent_ += count;
    }
}

void ControlHub::replyParameter(Engine& engine, const control::OscMessage& request, const std::string& path) {
    auto* sender = replySender(request);
    const auto* p = engine.params().find(path);
    if (sender == nullptr || p == nullptr) {
        return;
    }
    std::vector<control::OscMessage> one{parameterMessage(*p)};
    sendMessages(*sender, one);
}

void ControlHub::replyAll(Engine& engine, const control::OscMessage& request) {
    auto* sender = replySender(request);
    if (sender == nullptr) {
        return;
    }
    std::vector<control::OscMessage> messages;
    for (const auto* p : engine.params().ordered()) {
        if (p->flags().serialized) {
            messages.push_back(parameterMessage(*p));
        }
    }
    sendMessages(*sender, messages);
}

void ControlHub::replyPresets(Engine& engine, const control::OscMessage& request) {
    auto* sender = replySender(request);
    if (sender == nullptr) {
        return;
    }
    control::OscMessage m;
    m.address = map_.oscPrefix + "/presets";
    for (const auto& preset : engine.presets().presets()) {
        m.args.emplace_back(preset.name);
    }
    std::vector<control::OscMessage> one{std::move(m)};
    sendMessages(*sender, one);
}

void ControlHub::pushFeedback(Engine& engine) {
    if (!map_.feedbackEnabled || !feedback_.isOpen()) {
        return;
    }
    const bool primed = !feedbackCache_.empty();
    std::vector<control::OscMessage> changed;
    for (const auto* p : engine.params().ordered()) {
        if (!p->flags().serialized) {
            continue;
        }
        const std::size_t n = p->componentCount();
        auto& cached = feedbackCache_[p->path()];
        bool differs = cached.size() != n;
        if (!differs) {
            for (std::size_t c = 0; c < n; ++c) {
                if (cached[c] != p->baseComponent(c)) {
                    differs = true;
                    break;
                }
            }
        }
        if (!differs) {
            continue;
        }
        cached.resize(n);
        for (std::size_t c = 0; c < n; ++c) {
            cached[c] = p->baseComponent(c);
        }
        if (primed && oscWritten_.count(p->path()) == 0) {
            changed.push_back(parameterMessage(*p));
        }
    }
    sendMessages(feedback_, changed);
}

// ---- learn -----------------------------------------------------------------------------------

bool ControlHub::bindLastOsc(const std::string& signal, const std::string& parameter, bool asEvent) {
    if (!lastOsc_) {
        return false;
    }
    control::OscBinding b;
    b.address = lastOsc_->address;
    b.event = asEvent;
    b.target.signal = signal;
    b.target.parameter = parameter;
    map_.osc.push_back(std::move(b));
    return true;
}

ControlHub::Status ControlHub::status() const {
    Status s;
    s.oscOpen = osc_.isOpen();
    s.oscPort = osc_.port();
    s.oscBind = osc_.boundAddress();
    s.oscExposed = osc_.isOpen() && !control::isLoopbackAddress(s.oscBind);
    s.oscError = oscError_;
    s.osc = osc_.stats();
    s.midiOpen = midi_.isOpen();
    s.midiError = midiError_;
    s.midiSources = midi_.connectedSources();
    s.midiChosenAbsent = s.midiOpen && midiOpenFilter_ != midiFilter() &&
                         control::chooseMidiSources(midiFilter(), {}).chosenAbsent;
    s.midi = midi_.stats();
    s.applied = applied_;
    s.pickupHeld = mapper_.pickupHeld();
    s.unmatched = unmatched_;
    s.ignored = ignored_;
    s.feedbackOpen = feedback_.isOpen();
    s.feedbackError = feedbackError_;
    s.feedbackSent = feedbackSent_;
    s.clockMessages = clockMessages_;
    return s;
}

} // namespace avgen::app
