#pragma once

// Which chord is held (ADR-3396): its root, whether it is minor, and its third and fifth, from the notes sounding now.
// A pure function of them and of the reading before, so a song's notes give the same answer played or scrubbed.

#include <array>

namespace avgen::sonic {

// The notes sounding at an instant, by pitch class. This is all a source has to give: a keyboard or a notes file does
// today, and a listener that finds notes in audio could.
struct HeldNotes {
    std::array<float, 12> level{}; // per class (C = 0), the loudest one's velocity, 0 when none sounds
    int lowest = -1;               // the class of the lowest note, -1 when none sounds

    [[nodiscard]] unsigned mask() const;
    [[nodiscard]] bool any() const { return mask() != 0; }
    [[nodiscard]] bool operator==(const HeldNotes&) const = default;
};

struct NoteTrack;
// The notes of a track sounding at an instant, and those that began after `since`, however short.
[[nodiscard]] HeldNotes heldNotesAt(const NoteTrack& track, double seconds, double since);

struct Chord {
    int root = -1;       // 0..11, -1: nothing has been played
    int third = 4;       // semitones above the root: 3 minor, 4 major
    int fifth = 7;       // 7, or the 6 or 8 that is played instead
    float confidence = 0.0f; // 0..1: how well the notes make a chord on this root

    [[nodiscard]] bool minor() const { return third == 3; }
    [[nodiscard]] bool sameNotes(const Chord& o) const { return root == o.root && third == o.third && fifth == o.fifth; }
};

// `before` is the reading these notes follow on from without a silence between (root -1 after one). Triads and sevenths
// are found in any inversion. One note is a root with its major third. Notes that do not settle on one root keep the
// one before, unless another is clearly better.
[[nodiscard]] Chord findChord(const HeldNotes& held, const Chord& before);

// "C", "F#"; "-" for none.
[[nodiscard]] const char* pitchClassName(int pitchClass);

} // namespace avgen::sonic
