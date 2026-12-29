#pragma once

// The marks that contacts leave (ADR-3246): prints, dents, trails and the ground a crowd has worn. They last, so they are
// not looked for again at every frame: the ones made so far are kept beside the log and added to as it grows. That is a
// memory of the log and of nothing else -- made again from the start after a seek, it is the same -- and how much is left
// of a mark is worked out from the second alone.

#include "contact/rules.hpp"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace avgen::contact {

struct Mark {
    double at = 0.0;
    glm::vec3 point{0.0f}, normal{0.0f, 1.0f, 0.0f}, direction{0.0f, 0.0f, 1.0f};
    MarkShape shape = MarkShape::Foot;
    float length = 0.3f, width = 0.12f; // metres
    float depth = 0.0f, rim = 0.0f, wet = 0.0f, stain = 0.0f, glow = 0.0f, flatten = 0.0f;
    float lies = 1.0f; // seconds the grass takes to go down
    glm::vec3 color{1.0f};
    float tread = 0.0f; // of worn ground: how long the prints in it are, metres
    std::uint32_t storey = 0; // 1: something was marked over or under this place before, as on a bridge and on the ground below
    double lasts = kOpen, dries = 60.0, dims = 60.0; // seconds
    std::uint32_t drift = 0; // on what floats (`Floating::drift`): `point` is then where it is while that rests
    [[nodiscard]] bool operator==(const Mark&) const = default;
};

// A mark as it is at one second: each amount is what is left of it.
struct MarkNow {
    const Mark* mark = nullptr;
    float depth = 0.0f, rim = 0.0f, wet = 0.0f, stain = 0.0f, glow = 0.0f, flatten = 0.0f;
    float trodden = 0.0f; // of worn ground, 0..1: how much of it feet have covered. Each print in it is as deep as the first was
};

class Marks {
public:
    void clear();
    [[nodiscard]] bool empty() const { return lead_.empty() && crowd_.empty() && worn_.empty(); }
    // What the causes left, none of which began before one given earlier but by less than a step. A crowd's go in `crowd`.
    void add(const Cause& cause, const Responder& responder);
    // Those that show at `now`, the newest of each kind first. `now` is no earlier than the last cause: those that had gone by
    // then are forgotten.
    void at(double now, const RuleSet& rules, std::vector<MarkNow>& out) const;

    // A place a crowd has come down on. As its prints make room for newer ones the ground there takes them over: at each count
    // of `kWear` that has gone, `kCovered` of it is prints.
    static constexpr std::array<std::uint32_t, 5> kWear{1, 3, 8, 20, 45};
    static constexpr std::array<float, 5> kCovered{0.13f, 0.34f, 0.67f, 0.9f, 1.0f};
    static constexpr float kWornCell = 0.7f; // metres

private:
    struct Worn {
        Mark mark;
        std::uint32_t steps = 0;
        std::array<double, kWear.size()> at{};
        std::array<std::uint64_t, kWear.size()> print{}; // how many of the crowd's had been made with that one
    };
    using Cell = std::tuple<std::int32_t, std::int32_t, std::int32_t, std::uint32_t, std::uint32_t>; // place, rule, response
    void wear(const Mark& print, const Answer& answer);
    static void forget(std::vector<Mark>& list, std::uint32_t budget);
    [[nodiscard]] std::uint32_t storeyOf(const glm::vec3& point);

    std::vector<Mark> lead_, crowd_; // in the order they were made
    std::vector<Worn> worn_;         // in the order they were first trodden
    std::uint64_t printed_ = 0;      // how many have been in `crowd_`
    std::map<Cell, std::uint32_t> cells_;
    // By a square of ground: the heights marked there, and which storey each is of.
    std::unordered_map<std::uint64_t, std::vector<std::pair<float, std::uint32_t>>> storeys_;
    mutable std::vector<Answer> asked_; // scratch
};

// Of a crowd's share of marks, how many are its newest prints; the rest is the ground it has worn.
[[nodiscard]] constexpr std::uint32_t crowdPrints(std::uint32_t budget) { return (budget + 3) / 4; }

} // namespace avgen::contact
