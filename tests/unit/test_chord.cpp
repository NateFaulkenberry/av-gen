// ADR-3396: the chord held, from its notes: every triad and seventh in every inversion, single notes, and what does not
// settle on one root.

#include "sonic/chord.hpp"

#include <catch2/catch_test_macros.hpp>

#include <initializer_list>
#include <string>
#include <vector>

using namespace avgen;
using sonic::Chord;
using sonic::findChord;

namespace {

// MIDI keys, lowest first or not.
sonic::HeldNotes keys(const std::vector<int>& notes) {
    sonic::HeldNotes h;
    int lowest = 1000;
    for (const int n : notes) {
        h.level[static_cast<std::size_t>(n % 12)] = 0.8f;
        if (n < lowest) {
            lowest = n;
            h.lowest = n % 12;
        }
    }
    return h;
}

struct Kind {
    const char* name;
    std::vector<int> intervals;
    int third;
    int fifth;
};

const std::vector<Kind>& kinds() {
    static const std::vector<Kind> k{
        {"major", {0, 4, 7}, 4, 7},          {"minor", {0, 3, 7}, 3, 7},        {"diminished", {0, 3, 6}, 3, 6},
        {"seventh", {0, 4, 7, 10}, 4, 7},    {"major seventh", {0, 4, 7, 11}, 4, 7},
        {"minor seventh", {0, 3, 7, 10}, 3, 7}, {"half diminished", {0, 3, 6, 10}, 3, 6}};
    return k;
}

} // namespace

TEST_CASE("Triads and sevenths are found on every root in every inversion", "[harmony][chord][adr3396]") {
    for (const Kind& kind : kinds()) {
        for (int root = 0; root < 12; ++root) {
            for (std::size_t inversion = 0; inversion < kind.intervals.size(); ++inversion) {
                std::vector<int> notes;
                for (std::size_t i = 0; i < kind.intervals.size(); ++i) {
                    notes.push_back(48 + root + kind.intervals[i] + (i < inversion ? 12 : 0));
                }
                // After silence, and after a chord that has nothing to do with it.
                for (const int before : {-1, (root + 6) % 12, (root + 5) % 12, (root + 1) % 12}) {
                    INFO(kind.name << " on " << root << ", inversion " << inversion << ", after " << before);
                    const Chord c = findChord(keys(notes), Chord{before, 4, 7, 1.0f});
                    CHECK(c.root == root);
                    CHECK(c.third == kind.third);
                    CHECK(c.fifth == kind.fifth);
                    CHECK(c.confidence > 0.8f);
                }
            }
        }
    }
}

TEST_CASE("One note is a root with its major third and fifth", "[harmony][chord][adr3396]") {
    for (int root = 0; root < 12; ++root) {
        const Chord c = findChord(keys({60 + root}), Chord{});
        CHECK(c.root == root);
        CHECK(c.third == 4);
        CHECK(c.fifth == 7);
    }
    // The last note let go of a minor chord is still that chord's.
    const Chord c = findChord(keys({57}), findChord(keys({57, 60, 64}), Chord{}));
    CHECK(c.root == 9);
    CHECK(c.minor());
}

TEST_CASE("Two notes: a fifth, a fourth and thirds have their root", "[harmony][chord][adr3396]") {
    CHECK(findChord(keys({48, 55}), Chord{}).root == 0);  // C G
    CHECK(findChord(keys({43, 48}), Chord{}).root == 0);  // G below C
    CHECK(findChord(keys({48, 52}), Chord{}).root == 0);  // C E
    const Chord minor = findChord(keys({50, 53}), Chord{}); // D F
    CHECK(minor.root == 2);
    CHECK(minor.minor());
}

TEST_CASE("Notes that settle on no root keep the one before; with none before, some root is given", "[harmony][chord][adr3396]") {
    const Chord g{7, 4, 7, 1.0f};
    CHECK(findChord(keys({60, 61, 62}), g).root == 7);         // a cluster
    CHECK(findChord(keys({60, 61, 62, 63, 64}), g).root == 7);
    CHECK(findChord(keys({59, 62, 65, 68}), Chord{2, 3, 6, 1.0f}).root == 2); // B D F Ab: any of the four, so the one it was
    CHECK(findChord(keys({60, 64, 68}), Chord{4, 4, 8, 1.0f}).root == 4);     // C E G#: the same
    CHECK(findChord(keys({60, 65, 67}), Chord{0, 4, 7, 1.0f}).root == 0);     // C F G after C is C with a fourth
    CHECK(findChord(keys({60, 61, 62}), g).confidence < 0.4f);
    CHECK(findChord(keys({60, 61, 62}), Chord{}).root >= 0);
    // Nothing held is the reading before, whatever it was.
    CHECK(findChord(sonic::HeldNotes{}, g).root == 7);
    CHECK(findChord(sonic::HeldNotes{}, Chord{}).root == -1);
}

TEST_CASE("A note passing through a chord does not move its root", "[harmony][chord][adr3396]") {
    const std::vector<int> chord{48, 52, 55}; // C E G
    const Chord c = findChord(keys(chord), Chord{});
    REQUIRE(c.root == 0);
    for (int passing = 60; passing < 72; ++passing) {
        if (passing % 12 == 9) {
            continue; // with an A below or above it is A minor seventh
        }
        std::vector<int> notes = chord;
        notes.push_back(passing);
        INFO("passing " << passing);
        CHECK(findChord(keys(notes), c).root == 0);
    }
}
