#pragma once

// ADR-1700: the MIDI mapping engine. Takes the active mappings `resolveMidiMappings` picks for the
// scene, indexes them by message kind and number, and turns each message into writes on the
// existing destinations: a control channel (`control.<name>`, which routes then consume -- the
// modulation system stays the authority) or a parameter's base value, exactly the two things a
// binding has always written.
//
// What it adds to a binding's plain "value -> destination":
//   * the response: invert, curve, scale/offset, the min..max range, smoothing, relative encoders;
//   * note behaviour: a gate held while ANY note of its range is held (a fixed set of held notes,
//     released when their device goes away, the mapping leaves, or the scene changes), a toggle,
//     a trigger with or without velocity;
//   * the sustain pedal (CC 64): a key let go while its pedal is down holds its gate until the pedal comes up. Toggles,
//     triggers and actions are not touched by it, and a mapping of CC 64 itself still receives it;
//   * ADR-1606 pickup, as before, for the continuous kinds;
//   * several mappings on one destination combined by the destination's policy (replace, max, add).
//
// Threading: everything here runs on the engine thread. `rebuild` allocates (an edit, a scene
// change, a project load); `apply` and `advance` do not.

#include "control/control_map.hpp"
#include "control/midi.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace avgen::control {

// The destinations, implemented by the engine side (ControlHub) and by tests.
class MidiTargets {
public:
    virtual ~MidiTargets() = default;
    // A parameter's base component (component -1: the first), or nothing when the path is not in this scene.
    [[nodiscard]] virtual std::optional<float> parameter(const std::string& path, int component) = 0;
    virtual void setParameter(const std::string& path, int component, float value) = 0; // -1: every component
    // A held note on a parameter (ADR-3320): before a press writes it, after every write of any mapping, and when the
    // last key lets go. For whoever must know the value from before the key.
    virtual void keyDown(const std::string& /*path*/) {}
    virtual void keyWrote(const std::string& /*path*/, int /*component*/) {}
    virtual void keyUp(const std::string& /*path*/) {}
    // The write a release makes: it leaves alone whatever somebody else has set since the press (ADR-3342).
    virtual void releaseParameter(const std::string& path, int component, float value) {
        setParameter(path, component, value);
    }
    [[nodiscard]] virtual float signal(const std::string& name) = 0;
    // ADR-1612: whether the channel has a declared rest, i.e. a value a pickup knob takes over from.
    [[nodiscard]] virtual bool signalHasRest(const std::string& name) = 0;
    virtual void setSignal(const std::string& name, float value) = 0;
    virtual void pulseSignal(const std::string& name, float strength) = 0;
    // ADR-1705: an app action fired (a rising edge). The app performs it after the frame's messages; tests count it.
    virtual void action(MidiAction /*action*/) {}
};

enum class MidiDeviceState : std::uint8_t {
    Any,       // the mapping takes every device (or a name substring that some connected device matches)
    Connected, // its device is connected
    ByName,    // its device id is not here, a connected device has its name: that one is used
    Absent     // its device is not connected (the mapping is kept, and matches when it returns)
};
[[nodiscard]] const char* midiDeviceStateName(MidiDeviceState state);

// What the panel shows for each mapping, by id. Kept for every mapping of the map, active or not.
struct MidiMappingStatus {
    MidiMappingState state = MidiMappingState::Active;
    std::string by;
    MidiDeviceState device = MidiDeviceState::Any;
    bool destinationMissing = false; // no such parameter in this scene
    // ADR-1705: a rig mapping whose destination this scene lacks: kept, listed, not applied here. Not a warning.
    bool inactiveForScene = false;
    float lastInput = -1.0f;         // the last raw value (0..1) that matched, -1 none yet
    float lastOutput = -1.0f;        // the last value written, in the destination's units
    double lastSeconds = -1.0;       // when (the hub's clock)
    int held = 0;                    // notes holding a gate
    bool waitingForPickup = false;   // ADR-1606: the knob has not reached the value yet
};

class MidiMapper {
public:
    // Rebuilds from `map` for `sceneKey`. With `keepState` (an edit), a mapping that stays keeps its runtime state (a held
    // gate, a pickup latch, a relative position) and a gate whose mapping leaves is released first. Without it (a new
    // project, another scene), every gate is released and every mapping starts fresh.
    void rebuild(const ControlMap& map, std::string_view sceneKey, MidiTargets& targets, bool keepState = true);
    // The input's device table changed: device filters are resolved again (slot -> matches).
    void setDevices(const std::vector<MidiDeviceSlot>& devices);
    // One message (raw or decoded NRPN/RPN). DeviceRemoved releases that device's held notes. Returns how many mappings
    // it moved.
    int apply(const MidiMessage& message, MidiTargets& targets, double nowSeconds);
    // Once a frame, before its messages: closes the gates a tap left open for the frame it was in.
    void beginFrame(MidiTargets& targets);
    // Once a frame, after apply: smoothing.
    void advance(double dtSeconds, MidiTargets& targets);
    // Every gate low and every pedal up (the end of a take or a rehearsal).
    void releaseAll(MidiTargets& targets);
    // The toggle of the mapping `id` is on (ADR-3335: a take starts with the toggles it was recorded with).
    void latchToggle(std::string_view id);
    // The ids of the toggle mappings that are on.
    [[nodiscard]] std::vector<std::string> latchedToggles() const;
    // A knob's pickup latches let go (something else moved the targets: a project load, a preset).
    void resetPickup();

    [[nodiscard]] const MidiMappingStatus* status(std::string_view id) const;
    [[nodiscard]] std::size_t activeCount() const { return entries_.size(); }
    [[nodiscard]] std::uint64_t pickupHeld() const { return pickupHeld_; }

private:
    struct Held {
        std::uint16_t device = 0;
        std::uint8_t channel = 0;
        std::uint8_t note = 0;
        bool sustained = false; // the key is up and the pedal holds it
    };
    static constexpr std::size_t kMaxHeld = 16; // beyond it a gate stays high until the set empties
    struct Runtime {
        PickupState pickup;
        bool toggle = false;
        std::array<Held, kMaxHeld> held{};
        std::uint8_t heldCount = 0;
        bool heldOverflow = false;
        bool pressed = false;        // a note-on since the frame began (ADR-3320)
        bool releasePending = false; // let go in the frame it was pressed: the gate closes on the next one
        float relative = -1.0f; // relative encoder position 0..1, -1 not started
        bool smoothPrimed = false;
        float smoothValue = 0.0f;
        float smoothTarget = 0.0f;
        bool smoothing = false;
        bool high = false;        // ADR-1705: an action's source is above half-way (its rising edge fires)
        bool contributed = false; // has a value for max/add combination
        float contribution = 0.0f; // its current output, 0..1 on its own scale
    };
    struct Entry {
        MidiBinding binding;
        bool effectivePickup = false;
        MidiCombine combine = MidiCombine::Replace;
        std::vector<std::uint16_t> combineGroup; // the entries sharing this destination (max/add), itself included
        std::vector<bool> deviceMatches;          // by device slot
        Runtime rt;
        std::size_t status = 0;                   // index into statuses_
    };

    void indexEntry(std::uint16_t index);
    void resolveDevices(Entry& e);
    [[nodiscard]] bool deviceOk(const Entry& e, std::uint16_t device) const;
    [[nodiscard]] float shape(const Entry& e, float x) const;
    [[nodiscard]] float current01(const Entry& e, MidiTargets& targets) const; // -1 unknown
    void write(Entry& e, float y, MidiTargets& targets, double nowSeconds, bool release = false);
    void pulse(Entry& e, float y, MidiTargets& targets, double nowSeconds);
    void fireAction(Entry& e, bool high, MidiTargets& targets, double nowSeconds);
    void releaseGate(Entry& e, MidiTargets& targets);
    // Every held note has gone: the gate closes now, or on the next frame when it was also pressed in this one.
    void closeGate(Entry& e, MidiTargets& targets);
    void setPedal(std::uint16_t device, std::uint8_t channel, bool down, MidiTargets& targets);
    [[nodiscard]] bool pedalDown(std::uint16_t device, std::uint8_t channel) const {
        return (pedals_[device % pedals_.size()] >> (channel & 0x0F) & 1U) != 0;
    }
    static bool gateOpen(const Runtime& rt) { return rt.heldCount > 0 || rt.heldOverflow || rt.releasePending; }
    // After a gate's write or release: tells the targets when no key holds the parameter any more.
    void noteKeyWrite(const Entry& e, MidiTargets& targets) const;
    void collect(const MidiMessage& m);

    std::vector<Entry> entries_;
    std::vector<MidiMappingStatus> statuses_;
    std::unordered_map<std::string, std::size_t> statusIndex_;
    std::vector<MidiDeviceSlot> devices_;
    std::array<std::uint16_t, 64> pedals_{}; // by device slot, a bit per channel: the sustain pedal is down

    // The index: entries by (kind, number), and by kind for "any number" and the kinds without one.
    std::array<std::vector<std::uint16_t>, 128> byCc_, byNote_, byPoly_, byProgram_;
    std::vector<std::uint16_t> anyCc_, anyNote_, anyPoly_, anyProgram_, pitchBend_, pressure_, anyNrpn_, anyRpn_;
    std::unordered_map<std::uint16_t, std::vector<std::uint16_t>> byNrpn_, byRpn_;
    std::vector<std::uint16_t> scratch_; // candidates of one message (capacity kept; merged in order, never sorted)
    std::uint64_t pickupHeld_ = 0;
};

} // namespace avgen::control
