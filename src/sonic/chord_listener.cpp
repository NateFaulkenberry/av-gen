#include "sonic/chord_listener.hpp"

#include <algorithm>

namespace avgen::sonic {

void ChordListener::step(double dt, const HeldNotes& held) {
    changed_ = false;
    clock_ += std::max(dt, 0.0);
    const unsigned now = held.mask();
    const auto alone = [](unsigned mask) { return (mask & (mask - 1u)) == 0; };
    constexpr double kEdge = 1e-6; // a step lands on the instant or a rounding short of it
    bool take = false;
    if (now != held_) {
        if (now == 0) {
            // A stab shorter than it takes to settle still counts, but not each note of a run.
            take = !heardTaken_ && heardAdded_ && (!alone(held_) || heardFresh_);
        } else {
            const bool follows = held_ != 0;
            Chord before = follows ? heard_ : chord_;
            if (!follows) {
                before.third = 4; // after a silence only the root is remembered
                before.fifth = 7;
            }
            heard_ = findChord(held, before);
            heardAdded_ = (now & ~held_) != 0;
            heardFresh_ = !follows && clock_ - lastHeld_ >= 0.3;
            heardSince_ = clock_;
            heardTaken_ = false;
        }
        held_ = now;
    }
    if (now != 0) {
        lastHeld_ = clock_;
        const double needed = !heardAdded_ ? kReleaseSeconds : alone(now) ? kAloneSeconds : kChordSeconds;
        take = !heardTaken_ && clock_ - heardSince_ >= needed - kEdge;
    }
    if (!take || heard_.root < 0) {
        return;
    }
    heardTaken_ = true;
    changed_ = !heard_.sameNotes(chord_);
    chord_ = heard_;
}

void ChordListener::declare(signals::SignalBus& bus) {
    bus.setLabel(bus.declare("chord.root", 0.0f, 11.0f), "the chord's root (C 0 to B 11)");
    bus.setLabel(bus.declare("chord.minor"), "the chord is minor");
    bus.setLabel(bus.declare("chord.fifth", 6.0f, 8.0f), "the chord's fifth, in semitones above the root (6 diminished, 8 augmented)");
    bus.setLabel(bus.declare("chord.confidence"), "how clearly the notes make a chord (0 before any)");
    bus.setLabel(bus.declare("chord.change", 0.0f, 1.0f, true), "another chord");
}

void ChordListener::publish(signals::SignalBus& bus) const {
    const auto root = bus.find("chord.root");
    const auto minor = bus.find("chord.minor");
    const auto fifth = bus.find("chord.fifth");
    const auto confidence = bus.find("chord.confidence");
    const auto change = bus.find("chord.change");
    if (!root || !minor || !fifth || !confidence || !change) {
        return;
    }
    const bool any = chord_.root >= 0;
    bus.set(*root, any ? static_cast<float>(chord_.root) : 0.0f);
    bus.set(*minor, any && chord_.minor() ? 1.0f : 0.0f);
    bus.set(*fifth, static_cast<float>(chord_.fifth));
    bus.set(*confidence, any ? chord_.confidence : 0.0f);
    bus.setEvent(*change, changed_, 1.0f);
}

} // namespace avgen::sonic
