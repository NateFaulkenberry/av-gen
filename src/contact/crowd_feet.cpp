#include "contact/crowd_feet.hpp"

#include <algorithm>
#include <cmath>

namespace avgen::contact {

CrowdFeet::CrowdFeet(std::vector<CrowdMember> members) : members_(std::move(members)), lookOf_(members_.size(), nullptr) {
    for (std::size_t i = 0; i < members_.size(); ++i) {
        const CrowdMember& m = members_[i];
        if (m.skeleton == nullptr || m.clips == nullptr) {
            continue;
        }
        const auto [it, fresh] = looks_.try_emplace(m.clips);
        if (fresh) {
            it->second.size = bodySize(*m.skeleton);
            it->second.feet = contact::footJoints(*m.skeleton);
            it->second.soles = solesOf(*m.skeleton, it->second.feet, m.skins);
        }
        lookOf_[i] = &it->second;
    }
}

BodySize CrowdFeet::bodyOf(std::size_t i) const {
    BodySize size;
    if (lookOf_[i] != nullptr) {
        size = lookOf_[i]->size;
    } else {
        size.height = 1.7f;
    }
    size.radius *= members_[i].scale;
    size.height *= members_[i].scale;
    size.floor *= members_[i].scale;
    return size;
}

void CrowdFeet::step(const crowd::CrowdWorld& crowd, const std::function<void(const Down&)>& down) {
    constexpr double kStep = 1.0 / crowd::kStepsPerSecond;
    const std::int64_t k = crowd.step();
    if (k <= 0) {
        return;
    }
    const double now = static_cast<double>(k) * kStep;
    for (std::size_t i = 0; i < std::min(crowd.size(), members_.size()); ++i) {
        const CrowdMember& m = members_[i];
        Look* const look = lookOf_[i];
        if (look == nullptr || look->feet.empty()) {
            continue;
        }
        const crowd::AgentPose pose = crowd.pose(i, now);
        if (pose.clip == nullptr) {
            continue;
        }
        const int found = scene::findClip(*m.clips, *pose.clip);
        if (found < 0) {
            continue;
        }
        const auto index = static_cast<std::size_t>(found);
        const scene::AnimationClip& clip = (*m.clips)[index];
        const auto rate = static_cast<double>(pose.clipRate);
        if (clip.length() <= 1e-4f || !(rate > 0.0)) {
            continue;
        }
        const std::vector<scene::ContactTrack>* const known =
            m.contacts != nullptr && index < m.contacts->size() && !(*m.contacts)[index].empty() ? &(*m.contacts)[index] : nullptr;
        const double length = static_cast<double>(clip.length());
        const double to = (now - pose.clipOrigin) * rate;
        const double from = (std::max(now - kStep, pose.activityStart) - pose.clipOrigin) * rate;
        for (const FootTrack& track : look->tracks.tracks(*m.skeleton, *m.clips, index, look->feet, known, &look->soles)) {
            if (track.always) {
                continue;
            }
            for (const FootSpan& s : track.spans) {
                const double start = static_cast<double>(s.span.start) - static_cast<double>(clip.start);
                const double last = std::floor((to - start) / length);
                for (double turn = std::floor((from - start) / length) + 1.0; turn <= last; turn += 1.0) {
                    Down d;
                    d.person = i;
                    d.at = std::clamp(pose.clipOrigin + (start + turn * length) / rate, now - 0.999 * kStep, now); // as contact/recorder.cpp `within`
                    d.yaw = pose.yaw;
                    const float c = std::cos(pose.yaw);
                    const float sn = std::sin(pose.yaw);
                    // Where something at `p` of the model is `after` seconds from its coming down, if they go on as they do.
                    const auto place = [&](const glm::vec3& p, double after) {
                        const glm::vec2 gone = crowd.state().vel[i] * static_cast<float>(d.at + after - now);
                        return pose.position + glm::vec3(c * p.x + sn * p.z, 0.0f, c * p.z - sn * p.x) * m.scale + glm::vec3(gone.x, 0.0f, gone.y);
                    };
                    d.point = place(s.middle(0.0f), 0.0);
                    d.print = place(s.middle(s.flatFrom), static_cast<double>(s.flatFrom) / rate);
                    d.toes = pose.yaw + std::atan2(s.toes.x, s.toes.z);
                    d.sole = s.size * m.scale;
                    d.since = pose.activityStart;
                    d.speed = std::max(-s.falling.y * m.scale * pose.clipRate, 0.0f);
                    down(d);
                }
            }
        }
    }
}

} // namespace avgen::contact
