#include "contact/crowd_tally.hpp"

#include "contact/feet.hpp"

#include <algorithm>
#include <cmath>
#include <map>
#include <string>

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

// What one model does with its feet, shared by everyone drawn with it.
struct Look {
    BodySize size;
    std::vector<std::string> feet;
    FootLibrary tracks;
};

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

CrowdTally tallyCrowd(crowd::CrowdWorld crowd, std::span<const CrowdMember> members, const PlantField& plants,
                      double seconds, const std::function<bool()>& cancelled) {
    CrowdTally out;
    const std::size_t people = std::min(crowd.size(), members.size());
    if (people == 0 || !(seconds >= 0.0)) {
        return out;
    }
    out.people = static_cast<std::uint32_t>(people);
    const auto steps = static_cast<std::int64_t>(seconds * crowd::kStepsPerSecond + 1e-6);
    out.seconds.resize(static_cast<std::size_t>(steps / crowd::kStepsPerSecond) + 1);

    std::map<const void*, Look> looks;
    std::vector<Look*> lookOf(people, nullptr);
    for (std::size_t i = 0; i < people; ++i) {
        const CrowdMember& m = members[i];
        if (m.skeleton == nullptr || m.clips == nullptr) {
            continue;
        }
        const auto [it, fresh] = looks.try_emplace(m.clips);
        if (fresh) {
            it->second.size = bodySize(*m.skeleton);
            it->second.feet = contact::footJoints(*m.skeleton);
        }
        lookOf[i] = &it->second;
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
        for (std::size_t i = 0; i < people; ++i) {
            const crowd::AgentPose pose = crowd.pose(i, now);
            const CrowdMember& m = members[i];
            Look* const look = lookOf[i];
            if (k % kEvery == 0) {
                second.cells.push_back(cellOf(pose.position));
                const float radius = (look != nullptr ? look->size.radius : 0.25f) * m.scale;
                const float height = (look != nullptr ? look->size.height : 1.7f) * m.scale;
                const glm::vec2 at(pose.position.x, pose.position.z);
                plants.near(at - radius, at + radius, [&](std::uint32_t p) {
                    const Plant& plant = plants[p];
                    const glm::vec2 apart = glm::vec2(plant.root.x, plant.root.z) - at;
                    const float reach = radius + plant.radius;
                    if (glm::dot(apart, apart) <= reach * reach && plant.root.y < pose.position.y + height &&
                        plant.root.y + plant.height > pose.position.y) {
                        second.plants.push_back(p);
                    }
                });
            }
            if (look == nullptr || look->feet.empty() || pose.clip == nullptr || k == 0) {
                continue;
            }
            const int found = scene::findClip(*m.clips, *pose.clip);
            if (found < 0) {
                continue;
            }
            const auto index = static_cast<std::size_t>(found);
            const scene::AnimationClip& clip = (*m.clips)[index];
            if (clip.length() <= 1e-4f) {
                continue;
            }
            const std::vector<scene::ContactTrack>* const known =
                m.contacts != nullptr && index < m.contacts->size() && !(*m.contacts)[index].empty() ? &(*m.contacts)[index]
                                                                                                     : nullptr;
            const double length = static_cast<double>(clip.length());
            const double to = (now - pose.clipOrigin) * static_cast<double>(pose.clipRate);
            const double from = (std::max(now - kStep, pose.activityStart) - pose.clipOrigin) * static_cast<double>(pose.clipRate);
            for (const FootTrack& track :
                 look->tracks.tracks(*m.skeleton, *m.clips, index, look->feet, known)) {
                if (track.always) {
                    continue;
                }
                for (const FootSpan& s : track.spans) {
                    const double down = static_cast<double>(s.span.start) - static_cast<double>(clip.start);
                    second.footfalls += static_cast<std::uint32_t>(
                        std::max(0.0, std::floor((to - down) / length) - std::floor((from - down) / length)));
                }
            }
        }
        if ((k + 1) % crowd::kStepsPerSecond == 0 || k == steps) {
            sortUnique(second.plants);
            sortUnique(second.cells);
        }
    }
    return out;
}

} // namespace avgen::contact
