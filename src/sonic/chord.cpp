#include "sonic/chord.hpp"

#include "sonic/notes.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <initializer_list>

namespace avgen::sonic {

namespace {

constexpr unsigned shape(std::initializer_list<int> intervals) {
    unsigned m = 0;
    for (const int i : intervals) {
        m |= 1u << i;
    }
    return m;
}

// Intervals above the root. No sixth chords: C6 is the notes of Am7, and a seventh is by far the commoner reading.
constexpr std::array kShapes{
    shape({0, 4, 7}),     shape({0, 3, 7}),     shape({0, 3, 6}),     shape({0, 4, 8}),     shape({0, 5, 7}),
    shape({0, 2, 7}),     shape({0, 4, 7, 10}), shape({0, 4, 7, 11}), shape({0, 3, 7, 10}), shape({0, 3, 7, 11}),
    shape({0, 3, 6, 10}), shape({0, 3, 6, 9}),  shape({0, 5, 7, 10}), shape({0, 7}),        shape({0, 4}),
    shape({0, 3}),        shape({0, 4, 10}),    shape({0, 4, 11}),    shape({0, 3, 10}),
};

constexpr float kWhole = 1.2f;  // the fit of notes that are a chord and nothing else
constexpr float kLowest = 0.25f; // what being the lowest note is worth beside it

unsigned above(unsigned mask, int root) { return ((mask >> root) | (mask << (12 - root))) & 0xFFFu; }

// How well the notes make a chord on `root`: kWhole when they are one, under 1 for each note missing or left over.
float fit(unsigned mask, int root) {
    const unsigned notes = above(mask, root);
    if ((notes & 1u) == 0) {
        return 0.0f; // a root nobody plays
    }
    const auto count = [](unsigned m) { return static_cast<float>(std::popcount(m)); };
    float best = 0.0f;
    for (const unsigned s : kShapes) {
        const float hit = count(notes & s);
        const float over = count(notes & ~s);
        const float missing = count(s & ~notes);
        best = std::max(best, over + missing == 0.0f ? kWhole : (hit - over - missing) / count(notes));
    }
    return best;
}

} // namespace

unsigned HeldNotes::mask() const {
    unsigned m = 0;
    for (std::size_t c = 0; c < level.size(); ++c) {
        m |= level[c] > 0.0f ? 1u << c : 0u;
    }
    return m;
}

HeldNotes heldNotesAt(const NoteTrack& track, double seconds, double since) {
    HeldNotes held;
    float lowest = 1000.0f;
    const double from = std::min(since, seconds) - track.longest - 1e-9; // nothing that began before can still sound
    auto n = std::lower_bound(track.notes.begin(), track.notes.end(), from,
                              [](const NoteEvent& e, double t) { return e.start < t; });
    for (; n != track.notes.end() && n->start <= seconds; ++n) {
        if (n->end() <= seconds && n->start <= since) {
            continue;
        }
        float& level = held.level[static_cast<std::size_t>(n->key % 12)];
        level = std::max({level, n->velocity, 0.01f});
        if (n->pitch < lowest) {
            lowest = n->pitch;
            held.lowest = n->key % 12;
        }
    }
    return held;
}

Chord findChord(const HeldNotes& held, const Chord& before) {
    const unsigned mask = held.mask();
    if (mask == 0) {
        return before;
    }
    Chord out;
    if (std::popcount(mask) == 1) {
        out.root = std::countr_zero(mask);
        out.confidence = 0.6f;
        if (out.root == before.root) { // the last of a chord's notes to be let go
            out.third = before.third;
            out.fifth = before.fifth;
        }
        return out;
    }

    std::array<float, 12> alone{};
    std::array<float, 12> total{};
    for (int r = 0; r < 12; ++r) {
        const auto i = static_cast<std::size_t>(r);
        alone[i] = fit(mask, r);
        total[i] = (mask >> r & 1u) != 0 ? alone[i] + (held.lowest == r ? kLowest : 0.0f) : 0.0f;
    }
    const auto at = static_cast<std::size_t>(std::max_element(total.begin(), total.end()) - total.begin());
    float second = 0.0f;
    for (std::size_t r = 0; r < total.size(); ++r) {
        second = r == at ? second : std::max(second, total[r]);
    }
    const bool unclear = total[at] - second < 0.15f;
    out.root = static_cast<int>(at);
    if (before.root >= 0 && before.root != out.root) {
        const auto was = static_cast<std::size_t>(before.root);
        const bool asGood = (mask >> before.root & 1u) != 0 && alone[was] >= alone[at] - 0.05f;
        const float needed = alone[at] == kWhole ? 0.1f : 0.3f; // a whole chord needs less of a lead
        if (asGood || unclear || total[at] - total[was] < needed) {
            out.root = before.root;
        }
    }
    const float quality = alone[static_cast<std::size_t>(out.root)];
    out.confidence = std::clamp(quality * (unclear ? 0.5f : 1.0f), 0.0f, 1.0f);

    const auto level = [&](int interval) { return held.level[static_cast<std::size_t>((out.root + interval) % 12)]; };
    const bool sameRoot = out.root == before.root;
    if (level(3) > 0.0f || level(4) > 0.0f) {
        // Both: the one that was there, and with neither the major (the other is then a sharp ninth).
        const bool both = level(3) > 0.0f && level(4) > 0.0f;
        out.third = both ? (sameRoot ? before.third : 4) : (level(3) > 0.0f ? 3 : 4);
    } else if (sameRoot) {
        out.third = before.third;
    }
    if (level(7) <= 0.0f) {
        if (level(6) > 0.0f && out.third == 3) {
            out.fifth = 6;
        } else if (level(8) > 0.0f && out.third == 4) {
            out.fifth = 8;
        }
    }
    return out;
}

const char* pitchClassName(int pitchClass) {
    static constexpr std::array<const char*, 12> kNames{"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
    return pitchClass >= 0 && pitchClass < 12 ? kNames[static_cast<std::size_t>(pitchClass)] : "-";
}

} // namespace avgen::sonic
