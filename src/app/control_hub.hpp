#pragma once

// Live control (milestone 1.1, ADR-021): owns the OSC receiver and the MIDI input, applies the
// project's ControlMap every frame (bindings -> control signals / parameter bases, direct OSC
// commands -> engine actions), and keeps "learn" state for the UI. Runs entirely on the engine
// thread: the receivers only queue. Follow-ups: MIDI clock (Clock/Start/Continue/Stop feed a
// MidiClockTracker the engine can use as its tempo source) and OSC query/feedback (replies to
// "<prefix>/query", pushed "<prefix>/param/<path>" messages when parameters change).
//
// ADR-1700: MIDI performance mapping. The MIDI half of a frame is: drain the bounded inbox (ADR-1701),
// then per message, in arrival order: transport to the clock; device removals release held notes;
// NRPN/RPN decoding (ADR-1702); activity, the monitor and Learn; live Sonic input; then the mapper,
// which writes control channels and parameter bases. All of it before the sources publish
// `control.*` and before the routes run, so a message drained this frame is in this frame's
// parameters. The UI edits `map()` on the same thread and calls `mappingsChanged()`.

#include "control/control_map.hpp"
#include "control/midi.hpp"
#include "control/midi_clock.hpp"
#include "control/midi_learn.hpp"
#include "control/midi_mapper.hpp"
#include "control/midi_nrpn.hpp"
#include "control/osc.hpp"
#include "core/error.hpp"
#include "core/time.hpp"
#include "params/parameter.hpp"

#include <functional>
#include <map>
#include <array>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace avgen::app {

class Engine;
class TakePlayer;
class TakeRecorder;

class ControlHub {
public:
    ControlHub();
    ~ControlHub();
    ControlHub(const ControlHub&) = delete;
    ControlHub& operator=(const ControlHub&) = delete;

    [[nodiscard]] control::ControlMap& map() { return map_; }
    [[nodiscard]] const control::ControlMap& map() const { return map_; }
    // Replaces the map and (re)opens OSC/MIDI to match it. Errors are reported, not fatal
    // (a port in use leaves OSC closed; see status()). ADR-1705: the hub's rig is kept -- whatever `map.midiRig`
    // holds is replaced by it -- so a project load, a live scene switch or a new document never drops the rig.
    void setMap(control::ControlMap map);
    // ADR-3337: a take's own mappings play in place of map()'s while set. map() stays the document's: it is what is
    // edited and saved. The rig stays the hub's.
    void setPlayingMap(std::optional<control::ControlMap> map);
    // The mappings messages go through: the take's while one is set, otherwise map().
    [[nodiscard]] const control::ControlMap& activeMap() const { return playing_ ? *playing_ : map_; }
    // Opens/closes receivers (and the feedback sender) to match the current map (called by
    // setMap; call after editing the map's port/filter/feedback fields from the UI).
    void applyIo();
    void closeAll();
    // What the command line asked for this run: --midi, --osc-port, --osc-bind. It goes before what map() and the show
    // say for as long as the run lasts, whatever project is opened, and is never written in map(): no project takes it.
    struct RunAsk {
        std::optional<std::string> midi;
        std::optional<std::uint16_t> oscPort;
        bool osc = false; // listen for OSC whatever the project says
    };
    void setRunAsk(RunAsk ask);
    [[nodiscard]] const RunAsk& runAsk() const { return run_; }
    // What is listened for: the run's ask, then the show's and this machine's choice (MIDI), then map()'s.
    [[nodiscard]] bool midiWanted() const { return run_.midi || showMidi_ || machineMidi_ || map_.midiEnabled; }
    [[nodiscard]] bool oscWanted() const { return run_.osc || map_.oscEnabled; }
    [[nodiscard]] std::uint16_t oscPort() const { return run_.oscPort.value_or(map_.oscPort); }
    // A person picked an input to listen to: it goes in map(), and takes the place of the run's, the show's and the machine's.
    void chooseMidi(std::string filter);
    void chooseMidiOn(bool on);
    void chooseOscOn(bool on);
    void chooseOscPort(std::uint16_t port);
    // ADR-3419: map().midiFilter is what was chosen. While no connected device matches it, every input is listened
    // to; when one does again, only it. The exception is the command line's --midi filter, which is taken as it is.
    [[nodiscard]] bool midiFilterIsStrict(const std::string& filter) const { return run_.midi == filter; }
    // ADR-3444: during a show, this machine's chosen device in place of map()'s. map() is not touched, so nothing the
    // show does reaches the project. None: map()'s again.
    void setShowMidi(std::optional<std::string> filter);
    // ADR-3419: the same while live input is on outside a show.
    void setMachineMidi(std::optional<std::string> filter);
    // The filter the input is listened with: the run's, the show's or this machine's while there is one, otherwise map()'s.
    [[nodiscard]] const std::string& midiFilter() const {
        return run_.midi ? *run_.midi : showMidi_ ? *showMidi_ : machineMidi_ ? *machineMidi_ : map_.midiFilter;
    }
    void setMidiBackend(const control::MidiInput::BackendFactory& factory); // tests
    // Whether this hub may open live sources: the OSC receiver and feedback sender (`liveOsc`), and MIDI input
    // (`liveMidi`). ADR-2133: both OFF until something turns them on. The interactive editor does
    // (`app::liveControlFor`); a headless run, a render, a trace, a capture, the Director's scratch copy do not, unless
    // the run was started with --osc-port/--osc-bind or --midi. The map is kept either way (it is saved with the
    // project); only the sockets stay shut. `setLiveIo` sets both.
    void setLiveIo(bool enabled);
    void setLiveOsc(bool enabled);
    // ADR-3500: with a project that came from someone else, a place to send to is not opened (nor its name looked up) until
    // sending is on. Otherwise it is opened as soon as it is named, and answers go there. Read by the next setMap/applyIo.
    void setSendsOnlyWhenOn(bool only) { sendsOnlyWhenOn_ = only; }
    void setLiveMidi(bool enabled);
    // Off: no MIDI port on this Mac is opened, so a controller somebody is playing is not heard. Injected input
    // still arrives. E2E runs turn this off.
    void setSystemMidi(bool enabled);
    // How a port is opened. Tests replace it to see whether one would have been.
    using MidiOpener = std::function<Result<void>(control::MidiInput&, const std::string& filter)>;
    void setMidiOpener(MidiOpener opener) { midiOpener_ = std::move(opener); }
    [[nodiscard]] bool liveIo() const { return liveOsc_ || liveMidi_; }
    [[nodiscard]] bool liveOsc() const { return liveOsc_; }
    [[nodiscard]] bool liveMidi() const { return liveMidi_; }
    // ADR-2133: the interface the OSC receiver binds. This machine's choice, never a project's: 127.0.0.1 (this machine
    // only) unless `--osc-bind` asked for another. Anything but loopback logs a warning when it opens, because the
    // direct scheme sets any parameter by path with no authentication. Refuses a string that is not an IPv4 address
    // (nothing changes); reopens the receiver if it was open.
    [[nodiscard]] Result<void> setOscBind(const std::string& address);
    [[nodiscard]] const std::string& oscBind() const { return oscBind_; }

    // Per-frame: drains both inboxes and applies them to the engine, advances the MIDI clock to
    // the frame time and pushes parameter feedback. Returns the number of messages applied.
    std::size_t update(Engine& engine, const FrameTime& time);

    // Inject paths for tests and other transports.
    void injectMidi(std::span<const std::uint8_t> bytes, const std::string& source = "inject");
    void injectOsc(control::OscMessage message);

    // MIDI clock tracker (fed with Clock/Start/Continue/Stop; see Engine::setTempoSource).
    [[nodiscard]] control::MidiClockTracker& midiClock() { return clock_; }
    [[nodiscard]] const control::MidiClockTracker& midiClock() const { return clock_; }

    // Learn: the most recent messages seen (for the UI's "map last input to ...").
    [[nodiscard]] const std::optional<control::MidiMessage>& lastMidi() const { return lastMidi_; }
    // ADR-1063: the newest program change received while live Sonic input runs (the scene switcher's), taken once.
    [[nodiscard]] std::optional<int> takeProgramChange() {
        auto p = programChange_;
        programChange_.reset();
        return p;
    }
    [[nodiscard]] const std::optional<control::OscMessage>& lastOsc() const { return lastOsc_; }
    // Creates a binding from the last OSC message to `signal` (control channel) or a parameter path. Returns false when
    // nothing has been received yet. (MIDI is learned through learn(), ADR-1700.)
    bool bindLastOsc(const std::string& signal, const std::string& parameter = {}, bool asEvent = false);

    // ---- ADR-1700: MIDI performance mapping ----
    // The scene the scene-scope mappings are for (Engine::midiSceneKey). A change releases every gate and rebuilds.
    void setSceneKey(const std::string& key);
    [[nodiscard]] const std::string& sceneKey() const { return sceneKey_; }
    // The UI changed map()'s MIDI mappings: rebuilt before the next message, keeping held gates and pickup latches.
    void mappingsChanged() { rebuildPending_ = true; }
    // Lets every held key go, writing what a release writes.
    void releaseGates(Engine& engine);
    // Builds the mappings if they are due, and marks the toggles of `ids` as on.
    void latchToggles(Engine& engine, const std::vector<std::string>& ids);

    // ---- ADR-1705: the rig ----
    // Replaces the rig (the app's file, at start-up): applied on the next update, fresh (gates released).
    void setRig(std::vector<control::MidiBinding> rig);
    [[nodiscard]] const std::vector<control::MidiBinding>& rig() const { return map_.midiRig; }
    // Bumped whenever the rig's content changes (setRig, or an edit seen on rebuild): the app saves the rig file when it
    // differs from the revision it last saved. Never bumped by a project load.
    [[nodiscard]] std::uint64_t rigRevision() const { return rigRevision_; }
    // ADR-1705: the live scene steps mapped actions asked for since the last call (+1 next, -1 previous; summed), taken
    // once. The app performs them (Application::serviceLiveScenes), as it does a program change.
    [[nodiscard]] int takeLiveSceneSteps() {
        const int steps = liveSceneSteps_;
        liveSceneSteps_ = 0;
        return steps;
    }
    // The mapped Record / stop presses since the last call, taken once. The app performs them, in Perform only.
    [[nodiscard]] int takeRecordToggles() {
        const int presses = recordToggles_;
        recordToggles_ = 0;
        return presses;
    }
    // Actions fired through mappings since construction (tests and the panel).
    [[nodiscard]] std::uint64_t actionsFired() const { return actionsFired_; }
    [[nodiscard]] std::uint64_t messagesApplied() const { return applied_; }
    // ADR-3353: a running count of the messages a person sent from a MIDI device (control::isPersonPlaying).
    [[nodiscard]] std::uint64_t personMessages() const { return personMessages_; }
    [[nodiscard]] control::MidiMapper& mapper() { return mapper_; }
    [[nodiscard]] const control::MidiMapper& mapper() const { return mapper_; }
    [[nodiscard]] control::MidiLearn& learn() { return learn_; }
    [[nodiscard]] control::MidiMonitor& monitor() { return monitor_; }
    [[nodiscard]] const control::MidiMonitor& monitor() const { return monitor_; }
    // The input's device table as of this frame (index = device slot), and what each has sent.
    [[nodiscard]] const std::vector<control::MidiDeviceSlot>& midiDevices() const { return devices_; }
    struct DeviceActivity {
        double lastSeconds = -1.0;   // the hub clock when it last sent a channel or system message
        std::uint64_t messages = 0;
        std::uint64_t clock = 0;     // clock and transport messages (not shown in the monitor by default)
        std::array<double, 16> channelSeconds{};
        // ADR-3419: what was taken from it (a switched-off device's messages are not), for the receiving light.
        double heardSeconds = -1.0;
        double noteSeconds = -1.0;
        std::uint64_t notes = 0;
        int lastKey = -1;
        float lastVelocity = 0.0f;
        int lastChannel = -1;
        DeviceActivity() { channelSeconds.fill(-1.0); }
    };
    [[nodiscard]] const std::vector<DeviceActivity>& deviceActivity() const { return activity_; }
    // ADR-3419: what is heard from the chosen device (every one while it is away), live input on or off.
    struct Heard {
        bool receiving = false; // a message in the last half second
        std::uint64_t notes = 0;
        int lastKey = -1;       // -1: no note yet
        float lastVelocity = 0.0f;
        int lastChannel = -1;
    };
    [[nodiscard]] Heard heard(const std::string& chosen) const;
    // The choice a panel shows: before going live the saved one (null: none), which is what the show will listen to;
    // while live, and when --midi asked for a filter, the hub's.
    [[nodiscard]] std::string chosenMidiFilter(bool live, const std::string* saved) const;
    // Seconds on the hub's own clock (steady, from construction): what the activity times are measured on.
    [[nodiscard]] double clockSeconds() const;
    // Devices switched off on this machine (by stable id): their messages are shown, counted and otherwise ignored.
    void setDisabledDevices(std::vector<std::string> ids);
    [[nodiscard]] const std::vector<std::string>& disabledDevices() const { return disabledDevices_; }
    [[nodiscard]] bool deviceEnabled(std::uint16_t slot) const;
    // ADR-3359: the device whose clock, Start, Stop, Continue and song position are followed (by stable id), this
    // machine's choice. "" follows the first device that sends clock, for as long as it keeps sending.
    void setClockDevice(std::string id);
    [[nodiscard]] const std::string& clockDevice() const { return clockDevice_; }
    // A test seam: the input's device removal for an injected source (as unplugging it).
    void injectMidiRemoval(const std::string& source);

    struct Status {
        bool oscOpen = false;
        std::uint16_t oscPort = 0;
        std::string oscBind;        // ADR-2133: the address the receiver is bound to ("" when closed)
        bool oscExposed = false;    // open on an address other people's machines can reach
        std::string oscError;
        control::OscReceiver::Stats osc;
        bool midiOpen = false;
        std::string midiError;
        std::vector<std::string> midiSources;
        bool midiChosenAbsent = false; // ADR-3419: listening to every input because the chosen one is away
        control::MidiInput::Stats midi;
        std::uint64_t applied = 0;   // messages applied since start
        std::uint64_t pickupHeld = 0; // ADR-1606: knob moves held back by soft takeover
        std::uint64_t unmatched = 0; // messages no binding or direct command consumed
        std::uint64_t ignored = 0;   // ADR-1700: messages from a device switched off
        bool feedbackOpen = false;   // a feedback sender is open on map().feedbackHost
        std::string feedbackError;
        std::uint64_t feedbackSent = 0;  // parameter/preset messages sent (feedback + query replies)
        std::uint64_t clockMessages = 0; // MIDI real-time messages fed to the clock tracker
    };
    [[nodiscard]] Status status() const;

    // The engine-side sink for control signals and direct commands; separated so tests can drive
    // the hub without sockets.
    void applyMidi(Engine& engine, const control::MidiMessage& message);
    void applyOsc(Engine& engine, const control::OscMessage& message);

private:
    void applyTarget(Engine& engine, const control::BindingTarget& target, const control::Match& match);
    void applyMidiWith(Engine& engine, const control::MidiMessage& message, control::MidiTargets& targets, double now);
    void syncDevices();
    void openMidi();
    void listenInstead(std::optional<std::string>& slot, std::optional<std::string> filter);
    void followChosenMidi();
    void rebuildMappings(control::MidiTargets& targets);
    void noteRigChange();
    friend class HubTargets;
    friend class TakePlayer; // ADR-3337: a take's device table stands in for this machine's
    friend class TakeRecorder;
    void queueAction(control::MidiAction action);
    void performActions(Engine& engine);
    // Whether the clock and transport of this message's device are the ones followed now.
    [[nodiscard]] bool followsClock(const control::MidiMessage& message, bool replayed);
    // Query replies and feedback.
    [[nodiscard]] control::OscSender* replySender(const control::OscMessage& request);
    [[nodiscard]] control::OscMessage parameterMessage(const params::IParameter& parameter) const;
    void sendMessages(control::OscSender& sender, std::vector<control::OscMessage>& messages);
    void replyParameter(Engine& engine, const control::OscMessage& request, const std::string& path);
    void replyAll(Engine& engine, const control::OscMessage& request);
    void replyPresets(Engine& engine, const control::OscMessage& request);
    void pushFeedback(Engine& engine);

    control::ControlMap map_;
    std::optional<control::ControlMap> playing_; // ADR-3337
    control::OscReceiver osc_;
    control::MidiInput midi_;
    RunAsk run_;
    std::optional<std::string> showMidi_;          // ADR-3444
    std::optional<std::string> machineMidi_;       // ADR-3419
    std::string midiOpenFilter_;                  // what midi_ was last opened with
    std::uint64_t followedGeneration_ = 0;
    std::vector<std::uint16_t> switchedOff_;      // ADR-3419: devices just switched off, to release on the next update
    bool systemMidi_ = true;
    MidiOpener midiOpener_ = [](control::MidiInput& input, const std::string& filter) { return input.open(filter); };
    control::MidiClockTracker clock_;
    control::OscSender feedback_;      // map().feedbackHost:feedbackPort
    std::string feedbackTarget_;       // "host:port" the feedback sender is open on
    std::string feedbackError_;
    control::OscSender reply_;         // per-sender replies (opened on demand)
    std::string replyTarget_;
    std::string oscError_;
    bool liveOsc_ = false;   // ADR-2133
    bool sendsOnlyWhenOn_ = false;
    bool liveMidi_ = false;  // ADR-2133
    std::string oscBind_ = control::kOscLoopback;
    std::string midiError_;
    std::vector<control::OscMessage> oscScratch_;
    std::vector<control::MidiMessage> midiScratch_;
    std::vector<control::MidiMessage> drainScratch_;
    std::vector<control::OscMessage> injectedOsc_;
    std::optional<control::MidiMessage> lastMidi_;
    // ADR-1700
    control::MidiMapper mapper_;
    control::NrpnDecoder nrpn_;
    control::MidiLearn learn_;
    control::MidiMonitor monitor_;
    std::vector<control::MidiDeviceSlot> devices_;
    std::uint64_t deviceGeneration_ = ~0ull;
    std::vector<DeviceActivity> activity_;
    std::vector<std::string> disabledDevices_;
    std::vector<bool> deviceDisabled_; // by slot
    std::set<std::pair<std::uint16_t, std::uint8_t>> pedals_; // sustain pedals down: device, channel
    std::string clockDevice_;                    // ADR-3359
    std::string replayClockDevice_;              // the same, of the take being played
    std::optional<std::uint16_t> clockSlot_;     // automatic: the device held to
    std::uint64_t clockSeenNs_ = 0;              // its last clock, on the frame clock
    std::vector<control::MidiMessage> pendingTransport_; // Start, Stop, Continue, song position to play
    // What is down or away from rest now, as the message that put it there: held notes, pitch bend, the mod wheel and
    // channel pressure. A take that starts now begins with these (ADR-3335).
    std::map<std::uint64_t, control::MidiMessage> held_;
    // Keys let go that the sustain pedal still holds: the note on and the note off, under the same key as `held_`.
    std::map<std::uint64_t, std::pair<control::MidiMessage, control::MidiMessage>> sustained_;
    void noteHeld(const control::MidiMessage& message);
    std::string sceneKey_;
    bool rebuildPending_ = true;
    bool freshRebuild_ = true;  // a new map or scene: gates released, runtime state forgotten
    std::uint64_t ignored_ = 0;
    std::uint64_t personMessages_ = 0;
    std::uint64_t startNs_ = 0;
    std::optional<int> programChange_;
    // ADR-1705
    std::string rigFingerprint_;
    std::uint64_t rigRevision_ = 0;
    int liveSceneSteps_ = 0;
    int recordToggles_ = 0;
    int pendingPlayToggles_ = 0;
    bool pendingReturnToStart_ = false;
    std::uint64_t actionsFired_ = 0;
    std::optional<control::OscMessage> lastOsc_;
    std::unordered_map<std::string, std::vector<float>> feedbackCache_; // path -> last seen base components
    std::unordered_set<std::string> oscWritten_; // paths written through OSC this frame (no echo)
    std::uint64_t applied_ = 0;
    std::uint64_t unmatched_ = 0;
    std::uint64_t feedbackSent_ = 0;
    std::uint64_t clockMessages_ = 0;
    std::uint64_t frameNs_ = 0;
    bool ioApplied_ = false;
};

} // namespace avgen::app
