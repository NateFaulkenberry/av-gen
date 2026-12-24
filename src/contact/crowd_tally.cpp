#include "contact/crowd_tally.hpp"

#include <algorithm>
#include <cmath>

namespace avgen::contact {

namespace {

constexpr float kCell = 0.5f; // metres

std::uint64_t cellOf(const glm::vec3& p) {
    const auto x = static_cast<std::int32_t>(std::floor(p.x / kCell));
    const auto z = static_cast<std::int32_t>(std::floor(p.z / kCell));
    return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(x)) << 32) | static_cast<std::uint32_t>(z);
}

template <typename T> void sortUnique(std::vector<T>& v) {
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end()), v.end());
}

} // namespace

CrowdTotals CrowdTally::between(double from, double to) const {
    CrowdTotals out;
    if (seconds.empty() || to < from || to < 0.0) {
        return out;
    }
    std::vector<std::uint64_t> cells;
    const auto first = static_cast<std::size_t>(std::max(from, 0.0));
    const auto last = std::min(static_cast<std::size_t>(to), seconds.size() - 1);
    for (std::size_t s = first; s <= last; ++s) {
        out.footfalls += seconds[s].footfalls;
        out.plants.insert(out.plants.end(), seconds[s].plants.begin(), seconds[s].plants.end());
        cells.insert(cells.end(), seconds[s].cells.begin(), seconds[s].cells.end());
    }
    sortUnique(out.plants);
    sortUnique(cells);
    out.area = static_cast<float>(cells.size()) * kCell * kCell;
    return out;
}

CrowdTally tallyCrowd(crowd::CrowdWorld crowd, std::vector<CrowdMember> members, const PlantField& plants,
                      double seconds, const std::function<bool()>& cancelled) {
    CrowdTally out;
    const std::size_t people = std::min(crowd.size(), members.size());
    if (people == 0 || !(seconds >= 0.0)) {
        return out;
    }
    out.people = static_cast<std::uint32_t>(people);
    const auto steps = static_cast<std::int64_t>(seconds * crowd::kStepsPerSecond + 1e-6);
    out.seconds.resize(static_cast<std::size_t>(steps / crowd::kStepsPerSecond) + 1);

    CrowdFeet feet(std::move(members));
    if (const crowd::CrowdWorld::FeetFn note = crowd.feet()) { // kept here for the whole piece, and not by the crowd for a minute
        crowd.setFeet(
            [note, &out](const crowd::CrowdWorld& world, crowd::Footfalls&) {
                crowd::Footfalls fresh;
                note(world, fresh);
                for (std::size_t i = 0; i < fresh.size(); ++i) {
                    out.feet.push_back(fresh[i]);
                }
            },
            ~crowd.feetKey());
    }

    // Plants and ground are looked at fifteen times a second: at a run that is a third of a metre.
    constexpr std::int64_t kEvery = 4;
    constexpr double kStep = 1.0 / crowd::kStepsPerSecond;
    for (std::int64_t k = 0; k <= steps; ++k) {
        if (k % crowd::kStepsPerSecond == 0 && cancelled && cancelled()) {
            return {};
        }
        crowd.advanceToStep(k);
        const double now = static_cast<double>(k) * kStep;
        CrowdSecond& second = out.seconds[static_cast<std::size_t>(k / crowd::kStepsPerSecond)];
        for (std::size_t i = 0; i < people && k % kEvery == 0; ++i) {
            const glm::vec3 where = crowd.pose(i, now).position;
            second.cells.push_back(cellOf(where));
            const BodySize body = feet.bodyOf(i);
            const glm::vec2 at(where.x, where.z);
            plants.near(at - body.radius, at + body.radius, [&](std::uint32_t p) {
                const Plant& plant = plants[p];
                const glm::vec2 apart = glm::vec2(plant.root.x, plant.root.z) - at;
                const float reach = body.radius + plant.radius;
                if (glm::dot(apart, apart) <= reach * reach && plant.root.y < where.y + body.height &&
                    plant.root.y + plant.height > where.y) {
                    second.plants.push_back(p);
                }
            });
        }
        feet.step(crowd, [&](const CrowdFeet::Down&) { ++second.footfalls; });
        if ((k + 1) % crowd::kStepsPerSecond == 0 || k == steps) {
            sortUnique(second.plants);
            sortUnique(second.cells);
        }
    }
    return out;
}

} // namespace avgen::contact
