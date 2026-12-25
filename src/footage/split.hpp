#pragma once

// Where the actions are in filmed footage (ADR-3296): from the person found in each picture, the stretches of movement and of
// calm, which of them look like another try at the same thing, and which cannot be used and why. It says nothing about
// what an action IS: that is matched to the words of the person who filmed it, by whoever reads this.
//
// Plain arithmetic on what `findPerson` saw, so it is tested without a video.

#include "footage/footage.hpp"

#include <string>
#include <vector>

namespace avgen::footage {

// A small grey picture, for whether the camera moved.
struct Grey {
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> value;
};
[[nodiscard]] Grey greyOf(const Picture& picture, int width);
// How far the background moved from `a` to `b`, as a share of the picture's width; the boxes of the person are left out.
// 0 when the background has nothing to go by (a bare wall).
[[nodiscard]] double cameraShift(const Grey& a, const Box& boxA, const Grey& b, const Box& boxB);

// How different the picture is where the person is, 0 (the same) to 1 and over (nothing in common): a cut in an edited film
// changes it all at once.
[[nodiscard]] double changed(const Grey& a, const Box& boxA, const Grey& b, const Box& boxB);

struct Look { // one picture of the footage as it was measured
    Sighting person;
    double camera = 0.0; // cameraShift from the picture about a second before
    double change = 0.0; // changed from the picture just before
};

struct Problem {
    double from = 0.0;
    double to = 0.0;
    std::string why; // "the feet are out of the picture"
};

// Both feet leave the floor and the whole body rises. A small hop, under about a tenth of the body's height, is not told from
// standing on the toes and is left out.
struct Jump {
    double from = 0.0; // take-off and landing, good to about a twentieth of a second
    double to = 0.0;
    double height = 0.0; // how far the hips rise after the take-off, in body heights
};

// A hand that seems to rest on something, as far as one flat picture can tell.
struct Touch {
    double from = 0.0;
    double to = 0.0;
    std::string on; // "the floor", "the hips or legs", "the face"
};

struct Stretch {
    int id = 0;
    double from = 0.0;
    double to = 0.0;
    bool still = false;         // little movement: standing, an idle
    double movement = 0.0;      // body heights a second, the middle value
    double peak = 0.0;          // the same, at its fastest
    double peakAt = 0.0;
    double travel = 0.0;        // how far the hips go across the picture, in body heights
    bool calmStart = false;     // it begins and ends near rest, so it joins other clips easily
    bool calmEnd = false;
    std::vector<double> pauses; // quiet moments inside a long one: places to cut it
    std::vector<Jump> jumps;
    std::vector<Touch> touches;
    std::vector<int> like;      // other stretches that move much the same: another try at it
    bool usable = true;
    std::vector<Problem> problems;
    double useFrom = 0.0;       // the longest part without a problem; equal to useTo when there is none worth using
    double useTo = 0.0;
};

struct Split {
    std::vector<Stretch> stretches;
    std::vector<Problem> problems; // over the whole range
    std::vector<double> cuts;      // where an edited film jumps to another picture; no stretch goes across one
    double restSpeed = 0.0;        // what counts as at rest in this footage, body heights a second
};

// `looks` at an even `rate` a second, `aspect` the picture's width over its height.
[[nodiscard]] Split split(const std::vector<Look>& looks, double rate, double aspect);

} // namespace avgen::footage
