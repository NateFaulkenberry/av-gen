#pragma once

// The chord being played, step by step (ADR-3421): what chord.* publishes. It hears the notes held at each step and takes
// up a chord once its notes have stood for a moment, so a run of notes changes nothing. A function of the notes and the
// steps alone: a song's notes give the same chords played, scrubbed and rendered.

#include "signals/signal_bus.hpp"
#include "sonic/chord.hpp"

namespace avgen::sonic {

class ChordListener {
public:
    // How long notes must stand before they are a chord: two or more, one alone, and what is left when others are let go.
    static constexpr double kChordSeconds = 0.04;
    static constexpr double kAloneSeconds = 0.12;
    static constexpr double kReleaseSeconds = 0.25;

    // `dt`: the seconds since the last step, 0 for the first and after a jump.
    void step(double dt, const HeldNotes& held);

    [[nodiscard]] const Chord& chord() const { return chord_; } // root -1 before any
    [[nodiscard]] bool changed() const { return changed_; }     // the last step took up another chord

    // chord.root, chord.minor, chord.fifth, chord.confidence and chord.change.
    static void declare(signals::SignalBus& bus);
    void publish(signals::SignalBus& bus) const;

private:
    Chord chord_;
    bool changed_ = false;
    double clock_ = 0.0; // seconds of steps
    unsigned held_ = 0;
    Chord heard_;
    double heardSince_ = 0.0;
    bool heardAdded_ = false; // a note was added to make it, not let go
    bool heardFresh_ = false; // it began after a silence
    bool heardTaken_ = false;
    double lastHeld_ = -1.0e9;
};

} // namespace avgen::sonic
