#include "contact/feet.hpp"

#include "scene/animation.hpp"
#include "scene/scene_types.hpp"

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

std::vector<glm::vec3> posed(const std::vector<Soles::Point>& points, const scene::Skeleton& skeleton, const std::vector<glm::mat4>& model) {
    std::vector<glm::mat4> skin(skeleton.palette.size());
    for (std::size_t p = 0; p < skin.size(); ++p) {
        skin[p] = model[skeleton.palette[p]] * skeleton.inverseBind[p];
    }
    std::vector<glm::vec3> out;
    out.reserve(points.size());
    for (const Soles::Point& v : points) {
        glm::vec4 at(0.0f);
        for (int k = 0; k < 4; ++k) {
            if (v.weights[k] > 0.0f) {
                at += v.weights[k] * (skin[v.palette[k]] * glm::vec4(v.at, 1.0f));
            }
        }
        out.emplace_back(at);
    }
    return out;
}

float lowestOf(const std::vector<glm::vec3>& points) {
    float lo = std::numeric_limits<float>::max();
    for (const glm::vec3& p : points) {
        lo = std::min(lo, p.y);
    }
    return lo;
}

struct Box { // seen from above, the smallest that holds them all, whichever way it lies
    glm::vec2 middle{0.0f}, along{0.0f, 1.0f}, size{0.0f};
};

glm::vec2 across(glm::vec2 v) { return {-v.y, v.x}; }

Box boxAlong(const std::vector<glm::vec2>& points, glm::vec2 along) {
    glm::vec2 lo(std::numeric_limits<float>::max());
    glm::vec2 hi(std::numeric_limits<float>::lowest());
    for (const glm::vec2 p : points) {
        const glm::vec2 q(glm::dot(p, along), glm::dot(p, across(along)));
        lo = glm::min(lo, q);
        hi = glm::max(hi, q);
    }
    const glm::vec2 mid = 0.5f * (lo + hi);
    return {along * mid.x + across(along) * mid.y, along, hi - lo};
}

std::vector<glm::vec2> hullOf(std::vector<glm::vec2> p) {
    const auto before = [](glm::vec2 a, glm::vec2 b) { return a.x != b.x ? a.x < b.x : a.y < b.y; };
    std::sort(p.begin(), p.end(), before);
    p.erase(std::unique(p.begin(), p.end()), p.end());
    if (p.size() < 3) {
        return p;
    }
    std::vector<glm::vec2> hull;
    const auto pass = [&](auto from, auto to) {
        const std::size_t base = hull.size();
        for (; from != to; ++from) {
            while (hull.size() >= base + 2 &&
                   glm::dot(across(hull.back() - hull[hull.size() - 2]), *from - hull.back()) <= 0.0f) {
                hull.pop_back();
            }
            hull.push_back(*from);
        }
        hull.pop_back();
    };
    pass(p.begin(), p.end());
    pass(p.rbegin(), p.rend());
    return hull;
}

// The sole of a foot whose vertices are at `points` and whose joint is at `joint`, seen from above.
Box soleOf(const std::vector<glm::vec3>& points, const glm::vec3& joint) {
    // What is well off the ground is the instep and the leg, which nothing on the ground is the shape of.
    const float lo = lowestOf(points);
    const float under = joint.y > lo ? lo + 0.5f * (joint.y - lo) : std::numeric_limits<float>::max();
    std::vector<glm::vec2> low;
    for (const glm::vec3& p : points) {
        if (p.y <= under) {
            low.emplace_back(p.x, p.z);
        }
    }
    low = hullOf(std::move(low));
    constexpr glm::vec2 kFacing(0.0f, 1.0f);
    Box best = boxAlong(low, kFacing);
    for (std::size_t i = 0; i < low.size(); ++i) {
        const glm::vec2 edge = low[(i + 1) % low.size()] - low[i];
        if (glm::length(edge) < 1e-6f) {
            continue;
        }
        Box b = boxAlong(low, glm::normalize(edge));
        if (b.size.y > b.size.x) {
            b = {b.middle, across(b.along), {b.size.y, b.size.x}};
        }
        if (b.size.x * b.size.y < best.size.x * best.size.y) {
            best = b;
        }
    }
    if (best.size.x < 1.15f * best.size.y) {
        return boxAlong(low, kFacing); // round, as a hoof: it points as its owner does
    }
    // The joint is over the heel.
    const float ahead = glm::dot(best.middle - glm::vec2(joint.x, joint.z), best.along);
    if (std::abs(ahead) > 0.05f * best.size.x ? ahead < 0.0f : glm::dot(best.along, kFacing) < 0.0f) {
        best.along = -best.along;
    }
    return best;
}

// How the foot stands while it is down. It comes down heel first or toes first, and leaves a print once all of it is there.
void stand(FootSpan& f, const std::vector<Soles::Point>& points, const scene::Skeleton& skeleton, const scene::AnimationClip& clip,
           std::size_t joint, float floor) {
    const float length = clip.length();
    const float lasts = f.span.duration();
    const int steps = std::clamp(static_cast<int>(std::ceil(lasts * 60.0f)), 1, 120);
    std::vector<std::vector<glm::vec3>> at;
    std::vector<float> tilt; // least when it is flat
    std::size_t flattest = 0;
    glm::vec3 above(0.0f);
    for (int k = 0; k <= steps; ++k) {
        float t = f.span.start - clip.start + lasts * static_cast<float>(k) / static_cast<float>(steps);
        t = length > 1e-4f && t > length ? t - length : t;
        const std::vector<glm::mat4> model = modelAt(skeleton, clip, clip.start + t);
        const std::vector<glm::vec3>& now = at.emplace_back(posed(points, skeleton, model));
        const float lo = lowestOf(now);
        float up = 0.0f;
        for (const glm::vec3& p : now) {
            up += (p.y - lo) / static_cast<float>(now.size());
        }
        tilt.push_back(up);
        if (k == 0 || up < tilt[flattest]) {
            flattest = static_cast<std::size_t>(k);
            above = glm::vec3(model[joint][3]);
        }
    }
    const Box sole = soleOf(at[flattest], above);
    f.toes = {sole.along.x, 0.0f, sole.along.y};
    f.size = sole.size;
    const auto down = [&](std::size_t k) { return tilt[k] <= tilt[flattest] + 0.02f * sole.size.x; };
    std::size_t from = flattest;
    std::size_t to = flattest;
    while (from > 0 && down(from - 1)) {
        --from;
    }
    while (to + 1 < at.size() && down(to + 1)) {
        ++to;
    }
    const float each = lasts / static_cast<float>(steps);
    f.flatFrom = each * static_cast<float>(from);
    f.flatTo = each * static_cast<float>(to);
    // Those that lie on the ground when it is flat carry the rest of it along.
    const float lo = lowestOf(at[flattest]);
    const float low = lo + 0.25f * std::max(above.y - lo, 0.0f) + 1e-6f;
    std::vector<std::size_t> under;
    for (std::size_t i = 0; i < points.size(); ++i) {
        if (at[flattest][i].y <= low) {
            under.push_back(i);
        }
    }
    for (const std::vector<glm::vec3>& now : at) {
        glm::vec3 moved(0.0f);
        for (const std::size_t i : under) {
            moved += (now[i] - at[flattest][i]) / static_cast<float>(under.size());
        }
        f.middles.emplace_back(sole.middle.x + moved.x, floor, sole.middle.y + moved.z);
    }
}

} // namespace

glm::vec3 FootSpan::middle(float after) const {
    if (middles.size() < 2) {
        return middles.empty() ? joint : middles.front();
    }
    const float at = std::clamp(after / std::max(span.duration(), 1e-6f), 0.0f, 1.0f) * static_cast<float>(middles.size() - 1);
    const std::size_t k = std::min(static_cast<std::size_t>(at), middles.size() - 2);
    return glm::mix(middles[k], middles[k + 1], at - static_cast<float>(k));
}

Soles solesOf(const scene::Skeleton& skeleton, const std::vector<std::string>& feet, std::span<const scene::MeshData* const> skins) {
    Soles out;
    out.feet.resize(feet.size());
    if (feet.empty()) {
        return out;
    }
    std::vector<int> footOf(skeleton.palette.size(), -1); // whose foot each entry of the palette moves
    for (std::size_t p = 0; p < footOf.size(); ++p) {
        for (std::size_t k = 0; k < feet.size(); ++k) {
            const int foot = skeleton.find(feet[k]);
            const auto joint = static_cast<int>(skeleton.palette[p]);
            if (foot >= 0 && (joint == foot || under(skeleton, joint, foot))) {
                footOf[p] = static_cast<int>(k);
            }
        }
    }
    for (const scene::MeshData* mesh : skins) {
        if (mesh == nullptr || !mesh->skinned()) {
            continue;
        }
        for (std::size_t v = 0; v < mesh->vertices.size(); ++v) {
            const scene::SkinInfluence& s = mesh->skin[v];
            for (std::size_t k = 0; k < feet.size(); ++k) {
                float held = 0.0f;
                for (int i = 0; i < 4; ++i) {
                    held += s.joints[i] < footOf.size() && footOf[s.joints[i]] == static_cast<int>(k) ? s.weights[i] : 0.0f;
                }
                if (held > 0.5f) {
                    Soles::Point& p = out.feet[k].emplace_back();
                    p.at = mesh->vertices[v].position;
                    for (int i = 0; i < 4; ++i) {
                        const bool real = s.joints[i] < footOf.size();
                        p.palette[i] = real ? s.joints[i] : std::uint16_t{0};
                        p.weights[i] = real ? s.weights[i] : 0.0f;
                    }
                }
            }
        }
    }
    return out;
}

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
                                                  const std::vector<scene::ContactTrack>* known, const Soles* soles) {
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
            f.joint = glm::vec3(down.x, size.floor, down.z);
            if (soles != nullptr && i < soles->feet.size() && soles->feet[i].size() >= 3) {
                stand(f, soles->feet[i], skeleton, c, joint, size.floor);
                if (out[i].always) { // it shifts its weight, and stands where it stands
                    f.flatFrom = 0.0f;
                    f.flatTo = length;
                }
            }
            out[i].spans.push_back(f);
        }
    }
    return clips_.emplace(key, std::move(out)).first->second;
}

} // namespace avgen::contact
