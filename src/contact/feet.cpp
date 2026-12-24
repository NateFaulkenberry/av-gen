#include "contact/feet.hpp"

#include "scene/animation.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <span>

namespace avgen::contact {

namespace {

std::vector<std::string> nameWords(const std::string& name) {
    // Past the exporter's prefix: "mixamorig:LeftFoot".
    const std::size_t colon = name.rfind(':');
    std::vector<std::string> out;
    std::string word;
    char last = 0;
    for (const char c : colon == std::string::npos ? name : name.substr(colon + 1)) {
        const auto u = static_cast<unsigned char>(c);
        const bool capital = std::isupper(u) != 0 && std::islower(static_cast<unsigned char>(last)) != 0;
        if ((std::isalpha(u) == 0 || capital) && !word.empty()) {
            out.push_back(std::move(word));
            word.clear();
        }
        if (std::isalpha(u) != 0) {
            word += static_cast<char>(std::tolower(u));
        }
        last = c;
    }
    if (!word.empty()) {
        out.push_back(std::move(word));
    }
    return out;
}

bool contains(const std::vector<std::string>& words, std::string_view want) {
    return std::any_of(words.begin(), words.end(), [&](const std::string& w) { return w == want || w == std::string(want) + "s"; });
}

bool under(const scene::Skeleton& skeleton, int joint, int ancestor) {
    for (int j = skeleton.joints[static_cast<std::size_t>(joint)].parent; j >= 0;
         j = skeleton.joints[static_cast<std::size_t>(j)].parent) {
        if (j == ancestor) {
            return true;
        }
    }
    return false;
}

std::vector<glm::mat4> modelAt(const scene::Skeleton& skeleton, const scene::AnimationClip& clip, float time) {
    scene::Pose pose;
    scene::setRestPose(skeleton, pose);
    scene::sampleClip(clip, time, pose);
    std::vector<glm::mat4> model;
    scene::poseToModel(skeleton, pose, model);
    return model;
}

} // namespace

std::vector<std::string> footJoints(const scene::Skeleton& skeleton) {
    for (const std::string_view want : {"foot", "hoof", "paw", "ankle", "toe", "toebase"}) {
        std::vector<int> found;
        for (std::size_t j = 0; j < skeleton.joints.size(); ++j) {
            const std::vector<std::string> words = nameWords(skeleton.joints[j].name);
            // A rig's own machinery is named after the foot it moves.
            const bool helper = contains(words, "ik") || contains(words, "ctrl") || contains(words, "control") ||
                                contains(words, "pole") || contains(words, "target") || contains(words, "roll") ||
                                contains(words, "end") || contains(words, "mch") || contains(words, "org");
            if (!contains(words, want) || helper ||
                std::any_of(found.begin(), found.end(), [&](int f) { return under(skeleton, static_cast<int>(j), f); })) {
                continue;
            }
            found.push_back(static_cast<int>(j));
        }
        if (found.size() >= 2) {
            std::vector<std::string> out;
            for (const int j : found) {
                out.push_back(skeleton.joints[static_cast<std::size_t>(j)].name);
            }
            return out;
        }
    }
    return {};
}

std::string partName(const std::string& joint) {
    std::string side;
    std::string rest;
    for (const std::string& w : nameWords(joint)) {
        if (w == "l" || w == "left") {
            side = "left";
        } else if (w == "r" || w == "right") {
            side = "right";
        } else if (w != "def" && w != "bip" && w != "bone" && w != "x") {
            rest += (rest.empty() ? "" : "_") + w;
        }
    }
    if (rest.empty()) {
        rest = "part";
    }
    return side.empty() ? rest : side + "_" + rest;
}

BodySize bodySize(const scene::Skeleton& skeleton) {
    scene::Pose pose;
    scene::setRestPose(skeleton, pose);
    std::vector<glm::mat4> model;
    scene::poseToModel(skeleton, pose, model);
    glm::vec3 lo(std::numeric_limits<float>::max());
    glm::vec3 hi(std::numeric_limits<float>::lowest());
    for (const glm::mat4& m : model) {
        lo = glm::min(lo, glm::vec3(m[3]));
        hi = glm::max(hi, glm::vec3(m[3]));
    }
    BodySize size;
    if (model.empty() || !(hi.y > lo.y)) {
        return size;
    }
    size.height = (hi.y - lo.y) * 1.05f; // the crown is a little above the last joint
    // The narrower way across: arms held out are not what walks into a bush.
    size.radius = std::clamp(0.5f * std::min(hi.x - lo.x, hi.z - lo.z), 0.12f * size.height, 0.35f * size.height);
    size.floor = std::abs(lo.y) < 0.15f * size.height ? 0.0f : lo.y;
    return size;
}

const std::vector<FootTrack>& FootLibrary::tracks(const scene::Skeleton& skeleton,
                                                  const std::vector<scene::AnimationClip>& clips, std::size_t clip,
                                                  const std::vector<std::string>& joints,
                                                  const std::vector<scene::ContactTrack>* known) {
    const Key key{&skeleton, {static_cast<const void*>(&clips[clip]), clip}};
    if (const auto it = clips_.find(key); it != clips_.end()) {
        return it->second;
    }
    const scene::AnimationClip& c = clips[clip];
    std::vector<scene::ContactJoint> wanted;
    for (const std::string& j : joints) {
        wanted.push_back({j, scene::ContactKind::Foot});
    }
    const BodySize size = bodySize(skeleton);
    std::vector<scene::ContactTrack> found;
    // An analysis that found no stance at all was not made for a model this size.
    if (known == nullptr || std::all_of(known->begin(), known->end(), [](const scene::ContactTrack& t) { return t.spans.empty(); })) {
        // What counts as still and as down is a matter of size, and models come in metres, centimetres and inches.
        scene::ContactSettings settings;
        settings.speedThreshold *= size.height / 1.7f;
        settings.heightFloor = 0.01f * size.height;
        found = scene::detectContacts(skeleton, c, wanted, settings);
        known = &found;
    }
    std::vector<FootTrack> out(joints.size());
    for (std::size_t i = 0; i < joints.size(); ++i) {
        const auto t = std::find_if(known->begin(), known->end(), [&](const scene::ContactTrack& k) { return k.joint == joints[i]; });
        if (t == known->end() || t->jointIndex < 0) {
            continue;
        }
        const auto joint = static_cast<std::size_t>(t->jointIndex);
        const float length = c.length();
        out[i].ankle = t->lowest - size.floor;
        out[i].always = t->dutyCycle > 0.97f || length <= 1e-4f;
        std::vector<scene::ContactSpan> spans = t->spans;
        if (out[i].always) {
            spans.assign(1, scene::ContactSpan{0.0f, length, length});
        }
        for (scene::ContactSpan s : spans) {
            s.start += c.start; // they are counted from the clip's first key, which need not be at zero
            s.end += c.start;
            FootSpan f;
            f.span = s;
            const glm::vec3 down(modelAt(skeleton, c, s.start)[joint][3]);
            constexpr float kBefore = 1.0f / 30.0f;
            const float before = s.start - kBefore >= c.start ? s.start - kBefore : s.start - kBefore + length;
            const glm::vec3 above(modelAt(skeleton, c, before)[joint][3]);
            f.falling = out[i].always || length <= kBefore ? glm::vec3(0.0f) : (down - above) / kBefore;
            f.sole = glm::vec3(down.x, size.floor, down.z);
            out[i].spans.push_back(f);
        }
    }
    return clips_.emplace(key, std::move(out)).first->second;
}

} // namespace avgen::contact
