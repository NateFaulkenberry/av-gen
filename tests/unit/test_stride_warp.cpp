// Stride warping (Phase B §7, `PoseLayerKind::Stride`).
//
// **Why this is the load-bearing half of speed adaptation here, rather than clip blending.**
// `Gait::footSlip` across the shipping cast: 100 warnings, 51 entities, **97 of them the body
// moving slower than its own stride**, median ratio 0.250, Glowmere aliens at 0.016-0.042x with
// their playback-rate clamp already 7.5x below default and still saturated. Below the slowest
// authored clip there is nothing to blend toward and no rate left to give. The step has to get
// shorter in space.

#include "scene/animation.hpp"
#include "scene/pose_layers.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <cmath>
#include <optional>

using namespace avgen;
using Catch::Approx;

namespace {

// A body and a foot, both children of a `rig` wrapper that nothing animates -- which is the shape
// `alien-scout.glb` actually has, and the reason the origin joint is resolved from the clip's
// translation channels rather than taken as joint 0 (ADR-337).
scene::Skeleton walkerRig() {
    scene::Skeleton sk;
    sk.name = "walker";
    sk.joints.push_back(scene::Joint{"rig", -1, scene::Transform{}});
    sk.joints.push_back(scene::Joint{"body", 0, scene::Transform{}});
    sk.joints.push_back(scene::Joint{"foot.l", 0, scene::Transform{}});
    sk.palette = {0, 1, 2};
    sk.inverseBind = {glm::mat4(1.0f), glm::mat4(1.0f), glm::mat4(1.0f)};
    return sk;
}

// A clip that translates `body` (joint 1) so ADR-337's rule has something to find.
std::vector<scene::AnimationClip> travellingClip() {
    scene::AnimationClip clip;
    clip.name = "Walk";
    scene::AnimationChannel ch;
    ch.joint = 1;
    ch.path = scene::AnimationPath::Translation;
    ch.interpolation = scene::Interpolation::Linear;
    ch.times = {0.0f, 1.0f};
    ch.values.emplace_back(0.0f, 0.0f, 0.0f, 0.0f);
    ch.values.emplace_back(0.0f, 0.0f, 1.0f, 0.0f);
    clip.start = 0.0f;
    clip.duration = 1.0f;
    clip.channels.push_back(std::move(ch));
    return {clip};
}

scene::PoseLayer strideLayer(float ratio) {
    scene::PoseLayer layer;
    layer.name = "stride.l";
    layer.kind = scene::PoseLayerKind::Stride;
    layer.drive = scene::PoseLayerDrive::Manual;
    layer.strideJoint = "foot.l";
    layer.strideOrigin = "body";
    layer.strideRatio = ratio;
    layer.strideLift = 0.0f; // height left alone, so the horizontal claim is measured alone
    layer.weight = 1.0f;
    return layer;
}

// The foot a stride ahead of the body and half a metre up, which is a step at its apex.
scene::Pose steppingPose(const scene::Skeleton& sk) {
    scene::Pose pose;
    scene::setRestPose(sk, pose);
    pose.local[1].position = glm::vec3(0.0f, 1.0f, 2.0f);   // body
    pose.local[2].position = glm::vec3(0.0f, 1.2f, 2.8f);   // foot: 0.8 ahead, 0.2 up
    return pose;
}

struct Result {
    glm::vec3 foot{0.0f};
    scene::LayerResolution resolution = scene::LayerResolution::Inactive;
};

Result run(float ratio, float lo = 0.35f, float hi = 1.6f, float lift = 0.0f, float weight = 1.0f) {
    const scene::Skeleton sk = walkerRig();
    const std::vector<scene::AnimationClip> clips = travellingClip();
    scene::PoseLayer layer = strideLayer(ratio);
    layer.strideMin = lo;
    layer.strideMax = hi;
    layer.strideLift = lift;
    layer.weight = weight;
    scene::PoseLayerStack stack;
    const std::vector<std::string> problems = stack.bind({layer}, sk, clips);
    REQUIRE(problems.empty());
    scene::Pose pose = steppingPose(sk);
    stack.apply(sk, clips, 0.0, pose);
    Result out;
    out.foot = pose.local[2].position;
    out.resolution = stack.results().front();
    return out;
}

} // namespace

TEST_CASE("a ratio of one changes nothing at all", "[stride][layers]") {
    // The control arm, and it is the one that would catch a layer that scaled the wrong thing:
    // an implementation that scaled the joint's LOCAL translation about its parent, or that
    // measured the excursion from joint 0, would still move the foot here.
    const Result r = run(1.0f);
    CHECK(r.foot.x == Approx(0.0f).margin(1e-5));
    CHECK(r.foot.y == Approx(1.2f).margin(1e-5));
    CHECK(r.foot.z == Approx(2.8f).margin(1e-5));
    CHECK(r.resolution == scene::LayerResolution::Applied);
}

TEST_CASE("a body at half its authored speed takes half the step", "[stride][layers]") {
    // The foot stands 0.8 ahead of the body. At ratio 0.5 it should stand 0.4 ahead -- and the
    // body must not have moved, because stride warping shortens the step and never relocates the
    // character (§36: one authoritative movement result, and this is not it).
    const Result r = run(0.5f);
    INFO("foot at " << r.foot.x << "," << r.foot.y << "," << r.foot.z);
    CHECK(r.foot.z == Approx(2.0f + 0.4f).margin(1e-4));
    CHECK(r.resolution == scene::LayerResolution::Applied);
}

TEST_CASE("the excursion is measured from the body, not from the rig's wrapper", "[stride][layers]") {
    // **The assertion that catches ADR-337's mistake.** `rig` is joint 0 and nothing animates it;
    // `body` is what travels. Measuring from joint 0 would treat the body's whole 2.0 of travel as
    // stride and, at ratio 0.5, drag the foot back to 1.4 instead of 2.4.
    const Result r = run(0.5f);
    INFO("foot z " << r.foot.z << " (from-body expects 2.4, from-wrapper would give 1.4)");
    CHECK(r.foot.z == Approx(2.4f).margin(1e-4));
    CHECK(r.foot.z > 2.0f);
}

TEST_CASE("the clamp is reported rather than applied silently", "[stride][layers]") {
    // The Glowmere aliens sit at 0.016-0.042x. A twentieth of a stride is a character mincing, not
    // walking, so the layer clamps -- and says so, because a clamp nobody can see is exactly how
    // `Gait::playbackRate` sat saturated across the whole shipping cast with nothing reporting it.
    const Result low = run(0.02f, 0.35f, 1.6f);
    INFO("clamped foot z " << low.foot.z);
    CHECK(low.resolution == scene::LayerResolution::Clamped);
    // Clamped to 0.35, so the 0.8 excursion becomes 0.28, not 0.016.
    CHECK(low.foot.z == Approx(2.0f + (0.8f * 0.35f)).margin(1e-4));

    const Result high = run(9.0f, 0.35f, 1.6f);
    CHECK(high.resolution == scene::LayerResolution::Clamped);
    CHECK(high.foot.z == Approx(2.0f + (0.8f * 1.6f)).margin(1e-4));
}

TEST_CASE("the lift scales the swing above the ground, on a dial", "[stride][layers]") {
    // ADR-829. A short step does not lift the foot as high -- so the lift scales the foot's height
    // ABOVE ITS STANDING HEIGHT (the rest pose's, here y = 0), not its offset from the body. This
    // test used to assert the second, which is the definition that lifted Rook's PLANTED feet 0.12
    // off the ground whenever a walk started slow (the owner's report, 2026-09-25).
    // The foot is swung 1.2 above its standing height.
    const Result none = run(0.5f, 0.35f, 1.6f, 0.0f);
    CHECK(none.foot.y == Approx(1.2f).margin(1e-4));        // height untouched

    const Result full = run(0.5f, 0.35f, 1.6f, 1.0f);
    CHECK(full.foot.y == Approx(0.6f).margin(1e-4));        // the swing halved with the stride

    const Result partial = run(0.5f, 0.35f, 1.6f, 0.7f);
    INFO("partial lift y " << partial.foot.y);
    CHECK(partial.foot.y > full.foot.y);
    CHECK(partial.foot.y < none.foot.y);
}

TEST_CASE("a planted foot stays planted, and the stance keeps its width", "[stride][layers]") {
    // ADR-829, the owner's bug in miniature. A foot on the ground (at its standing height) has no
    // swing, so no stride ratio and no lift may move it vertically; and the step is along the body's
    // forward axis, so the lateral offset -- the stance width -- is not a stride either.
    const scene::Skeleton sk = walkerRig();
    const std::vector<scene::AnimationClip> clips = travellingClip();
    scene::PoseLayer layer = strideLayer(0.4f);
    layer.strideMin = 0.4f;
    layer.strideLift = 0.75f; // Rook's
    scene::PoseLayerStack stack;
    REQUIRE(stack.bind({layer}, sk, clips).empty());
    scene::Pose pose;
    scene::setRestPose(sk, pose);
    pose.local[1].position = glm::vec3(0.0f, 1.0f, 2.0f);   // body: hips a metre up
    pose.local[2].position = glm::vec3(0.15f, 0.0f, 2.3f);  // foot: planted, 0.15 to the side, 0.3 ahead
    stack.apply(sk, clips, 0.0, pose);
    const glm::vec3 foot = pose.local[2].position;
    INFO("foot " << foot.x << "," << foot.y << "," << foot.z);
    CHECK(foot.y == Approx(0.0f).margin(1e-5));              // still on the ground (was 0.45 before)
    CHECK(foot.x == Approx(0.15f).margin(1e-5));             // stance width kept (was 0.06)
    CHECK(foot.z == Approx(2.0f + 0.3f * 0.4f).margin(1e-4)); // the step itself shortened
}

TEST_CASE("weight fades the correction rather than switching it", "[stride][layers]") {
    // §63: every procedural layer must be disableable, and a weight is how. Half weight is half
    // the correction, which is what lets a scene ease it in.
    const Result off = run(0.5f, 0.35f, 1.6f, 0.0f, 0.0f);
    CHECK(off.resolution == scene::LayerResolution::Inactive);
    CHECK(off.foot.z == Approx(2.8f).margin(1e-5)); // untouched

    const Result half = run(0.5f, 0.35f, 1.6f, 0.0f, 0.5f);
    // Full correction lands at 2.4 from 2.8, so half of it is 2.6.
    CHECK(half.foot.z == Approx(2.6f).margin(1e-4));
}

TEST_CASE("a stride layer that names a joint this rig lacks says so", "[stride][layers]") {
    // §64: do not hide failures. A typo in a joint name must not be a silent no-op, which is the
    // failure the whole layer stack was built to stop repeating.
    const scene::Skeleton sk = walkerRig();
    const std::vector<scene::AnimationClip> clips = travellingClip();
    scene::PoseLayer layer = strideLayer(0.5f);
    layer.strideJoint = "foot.typo";
    scene::PoseLayerStack stack;
    const std::vector<std::string> problems = stack.bind({layer}, sk, clips);
    INFO((problems.empty() ? std::string("no problems reported") : problems.front()));
    CHECK_FALSE(problems.empty());

    // And a layer whose joint and origin are the same joint scales an excursion that is always
    // zero -- a no-op that looks like a working layer, so it is refused too.
    scene::PoseLayer same = strideLayer(0.5f);
    same.strideOrigin = same.strideJoint;
    scene::PoseLayerStack stack2;
    CHECK_FALSE(stack2.bind({same}, sk, clips).empty());
}

// ---- Secondary motion (Phase B §26-§28) -------------------------------------------------------

namespace {

scene::PoseLayer secondaryLayer() {
    scene::PoseLayer layer;
    layer.name = "breath";
    layer.kind = scene::PoseLayerKind::Secondary;
    layer.drive = scene::PoseLayerDrive::Manual;
    layer.mask.joints = {"body", "foot.l"};
    layer.secondaryDegrees = 6.0f;
    layer.secondaryPeriod = 4.0f;
    layer.secondarySpread = 0.25f;
    layer.secondaryStillness = 0.6f;
    layer.weight = 1.0f;
    return layer;
}

scene::Pose secondaryAt(double now, float speed) {
    const scene::Skeleton sk = walkerRig();
    const std::vector<scene::AnimationClip> clips = travellingClip();
    scene::PoseLayer layer = secondaryLayer();
    layer.bodySpeed = speed;
    scene::PoseLayerStack stack;
    const std::vector<std::string> problems = stack.bind({layer}, sk, clips);
    INFO((problems.empty() ? std::string("none") : problems.front()));
    REQUIRE(problems.empty());
    scene::Pose pose;
    scene::setRestPose(sk, pose);
    stack.apply(sk, clips, now, pose);
    return pose;
}

float angleOf(const glm::quat& q) { return 2.0f * std::acos(std::clamp(std::abs(q.w), 0.0f, 1.0f)); }

} // namespace

TEST_CASE("secondary motion is a pure function of the timeline second", "[secondary][layers][determinism]") {
    // **ADR-360, and the reason this is a sine rather than a noise field.** Anything that
    // accumulated per frame would make a scrubbed frame differ from a played one. Asked for the
    // same second twice, out of order, with other work in between.
    const scene::Pose a = secondaryAt(7.25, 0.0f);
    (void)secondaryAt(99.0, 0.4f);
    const scene::Pose b = secondaryAt(7.25, 0.0f);
    REQUIRE(a.size() == b.size());
    for (std::size_t j = 0; j < a.size(); ++j) {
        INFO("joint " << j);
        CHECK(a.local[j].rotation.w == Approx(b.local[j].rotation.w).margin(1e-7));
        CHECK(a.local[j].rotation.x == Approx(b.local[j].rotation.x).margin(1e-7));
    }
}

TEST_CASE("a standing body breathes and a walking one does not", "[secondary][layers]") {
    // The fade is what stops idle life fighting a gait. Sampled at a quarter period, which is the
    // peak of the sine, so "it moved" is answerable.
    const scene::Pose still = secondaryAt(1.0, 0.0f);      // period 4, so t=1 is the peak
    const scene::Pose walking = secondaryAt(1.0, 5.0f);    // well past `stillness`

    const float stillAngle = angleOf(still.local[1].rotation);
    const float walkAngle = angleOf(walking.local[1].rotation);
    INFO("standing " << glm::degrees(stillAngle) << " deg, walking " << glm::degrees(walkAngle) << " deg");
    CHECK(stillAngle > glm::radians(3.0f));   // it really is moving
    CHECK(walkAngle < glm::radians(0.01f));   // and really is not, once travelling
}

TEST_CASE("the motion travels up the body instead of moving it rigidly", "[secondary][layers]") {
    // `spread` is what makes a chest and a head different phases of one breath. With it at zero
    // they are identical, which reads as a mechanism; the pair is the assertion.
    const scene::Pose spread = secondaryAt(0.6, 0.0f);
    const float a = angleOf(spread.local[1].rotation);
    const float b = angleOf(spread.local[2].rotation);
    INFO("joint 1 " << glm::degrees(a) << " deg, joint 2 " << glm::degrees(b) << " deg");
    CHECK(std::abs(a - b) > glm::radians(0.2f));

    // The control: no spread, and the two joints agree.
    const scene::Skeleton sk = walkerRig();
    const std::vector<scene::AnimationClip> clips = travellingClip();
    scene::PoseLayer layer = secondaryLayer();
    layer.secondarySpread = 0.0f;
    scene::PoseLayerStack stack;
    REQUIRE(stack.bind({layer}, sk, clips).empty());
    scene::Pose pose;
    scene::setRestPose(sk, pose);
    stack.apply(sk, clips, 0.6, pose);
    CHECK(angleOf(pose.local[1].rotation) == Approx(angleOf(pose.local[2].rotation)).margin(1e-5));
}

TEST_CASE("secondary motion oscillates rather than drifting", "[secondary][layers]") {
    // A layer that accumulated would wind the body up over a minute. Sampled a whole number of
    // periods apart, the pose must be the same -- which an accumulator could not manage.
    const scene::Pose t0 = secondaryAt(0.0, 0.0f);
    const scene::Pose t40 = secondaryAt(40.0, 0.0f); // ten full periods
    CHECK(angleOf(t0.local[1].rotation) == Approx(angleOf(t40.local[1].rotation)).margin(1e-5));
    // And half a period away it is on the other side of zero, so this is not a constant.
    const scene::Pose t2 = secondaryAt(2.0, 0.0f);
    CHECK(angleOf(t2.local[1].rotation) == Approx(angleOf(t0.local[1].rotation)).margin(1e-5));
    const scene::Pose t1 = secondaryAt(1.0, 0.0f);
    CHECK(angleOf(t1.local[1].rotation) > glm::radians(3.0f));
}

// ---- Movement lean (Phase B §19, the pose half of B.F) ----------------------------------------

namespace {

scene::PoseLayer leanLayer() {
    scene::PoseLayer layer;
    layer.name = "lean";
    layer.kind = scene::PoseLayerKind::Lean;
    layer.drive = scene::PoseLayerDrive::Manual;
    layer.mask.joints = {"body"};
    layer.leanDegreesPerAccel = 3.0f;
    layer.leanDegreesPerTurn = 6.0f;
    layer.leanMaxDegrees = 9.0f;
    layer.weight = 1.0f;
    return layer;
}

scene::Pose leanAt(const glm::vec3& accel, float turnRate, float maxDeg = 9.0f,
                   scene::LayerResolution* outRes = nullptr) {
    const scene::Skeleton sk = walkerRig();
    const std::vector<scene::AnimationClip> clips = travellingClip();
    scene::PoseLayer layer = leanLayer();
    layer.bodyAcceleration = accel;
    layer.bodyTurnRate = turnRate;
    layer.leanMaxDegrees = maxDeg;
    scene::PoseLayerStack stack;
    const std::vector<std::string> problems = stack.bind({layer}, sk, clips);
    INFO((problems.empty() ? std::string("none") : problems.front()));
    REQUIRE(problems.empty());
    scene::Pose pose;
    scene::setRestPose(sk, pose);
    stack.apply(sk, clips, 0.0, pose);
    if (outRes != nullptr) {
        *outRes = stack.results().front();
    }
    return pose;
}

// The tilt about an axis, signed, in degrees.
float tiltAbout(const glm::quat& q, const glm::vec3& axis) {
    const glm::vec3 v = glm::vec3(q.x, q.y, q.z);
    const float s = glm::dot(v, axis);
    return glm::degrees(2.0f * std::atan2(s, q.w));
}

} // namespace

TEST_CASE("a body accelerating leans forward and a braking one leans back", "[lean][layers]") {
    // §19. The sign is the assertion: a lean that went the wrong way would still be "a lean", and
    // would read as a character being shoved from in front.
    const scene::Pose forward = leanAt(glm::vec3(0.0f, 0.0f, 2.0f), 0.0f);   // accelerating +Z
    const scene::Pose braking = leanAt(glm::vec3(0.0f, 0.0f, -2.0f), 0.0f);  // braking

    const float f = tiltAbout(forward.local[1].rotation, glm::vec3(1.0f, 0.0f, 0.0f));
    const float b = tiltAbout(braking.local[1].rotation, glm::vec3(1.0f, 0.0f, 0.0f));
    INFO("accelerating pitch " << f << " deg, braking pitch " << b << " deg");
    CHECK(f < -1.0f);          // nose down, into the direction of travel
    CHECK(b > 1.0f);           // and the other way when braking
    CHECK(f == Approx(-b).margin(1e-3));
}

TEST_CASE("the lean is in the body's frame, not the world's", "[lean][layers]") {
    // **The assertion that catches the mistake this layer is most likely to have.** The context
    // converts the acceleration to the rig's model space, so +Z is the body's own forward whichever
    // way it faces in the world. A layer fed world-space acceleration would lean correctly for a
    // character walking north and lean *sideways* for one walking east, and both look plausible in
    // isolation.
    //
    // Here that is asserted at the layer's own boundary: the same body-frame acceleration must
    // produce the same tilt, and a lateral one must produce roll rather than pitch.
    const scene::Pose ahead = leanAt(glm::vec3(0.0f, 0.0f, 2.0f), 0.0f);
    const scene::Pose sideways = leanAt(glm::vec3(2.0f, 0.0f, 0.0f), 0.0f);

    const float aheadPitch = tiltAbout(ahead.local[1].rotation, glm::vec3(1.0f, 0.0f, 0.0f));
    const float aheadRoll = tiltAbout(ahead.local[1].rotation, glm::vec3(0.0f, 0.0f, 1.0f));
    const float sidePitch = tiltAbout(sideways.local[1].rotation, glm::vec3(1.0f, 0.0f, 0.0f));
    const float sideRoll = tiltAbout(sideways.local[1].rotation, glm::vec3(0.0f, 0.0f, 1.0f));
    INFO("ahead pitch " << aheadPitch << " roll " << aheadRoll << "; sideways pitch " << sidePitch
                        << " roll " << sideRoll);
    CHECK(std::abs(aheadPitch) > 4.0f);
    CHECK(std::abs(aheadRoll) < 0.5f);
    CHECK(std::abs(sidePitch) < 0.5f);
    CHECK(std::abs(sideRoll) > 4.0f);
}

TEST_CASE("a turn leans the body into the inside of it", "[lean][layers]") {
    // Turn rate is a separate input from lateral acceleration, even though the two usually agree:
    // a body turning on the spot has a turn rate and no acceleration at all.
    scene::LayerResolution res{};
    const scene::Pose turning = leanAt(glm::vec3(0.0f), 1.0f, 9.0f, &res);
    const float roll = tiltAbout(turning.local[1].rotation, glm::vec3(0.0f, 0.0f, 1.0f));
    INFO("turning roll " << roll << " deg");
    CHECK(std::abs(roll) > 4.0f);
    CHECK(res == scene::LayerResolution::Applied);

    // And the other way round.
    const scene::Pose other = leanAt(glm::vec3(0.0f), -1.0f);
    CHECK(tiltAbout(other.local[1].rotation, glm::vec3(0.0f, 0.0f, 1.0f)) == Approx(-roll).margin(1e-3));
}

TEST_CASE("the lean limit is a magnitude, and it is reported", "[lean][layers]") {
    // **Stated as a magnitude, not as a yes/no** (testing.md #20). The question is not "does it
    // clamp" but "what does it clamp to, and does a diagonal stay diagonal".
    scene::LayerResolution res{};
    // 10 m/s^2 diagonally: 30 degrees of pitch and 30 of roll before the limit, 42.4 combined.
    const scene::Pose hard = leanAt(glm::vec3(10.0f, 0.0f, 10.0f), 0.0f, 9.0f, &res);
    const float pitch = tiltAbout(hard.local[1].rotation, glm::vec3(1.0f, 0.0f, 0.0f));
    const float roll = tiltAbout(hard.local[1].rotation, glm::vec3(0.0f, 0.0f, 1.0f));
    const float magnitude = std::sqrt((pitch * pitch) + (roll * roll));
    INFO("pitch " << pitch << " roll " << roll << " magnitude " << magnitude);
    CHECK(res == scene::LayerResolution::Clamped);
    // Clamped to the limit as a pair, so it is still on the diagonal rather than squared off.
    CHECK(magnitude == Approx(9.0f).margin(0.4f));
    CHECK(std::abs(std::abs(pitch) - std::abs(roll)) < 0.5f);

    // The unclamped control, so "Clamped" above is a measurement and not the only answer this
    // layer can give (ADR-182).
    scene::LayerResolution small{};
    (void)leanAt(glm::vec3(0.0f, 0.0f, 1.0f), 0.0f, 9.0f, &small);
    CHECK(small == scene::LayerResolution::Applied);
}

TEST_CASE("a standing body does not lean, and weight fades it", "[lean][layers]") {
    scene::LayerResolution res{};
    const scene::Pose still = leanAt(glm::vec3(0.0f), 0.0f, 9.0f, &res);
    CHECK(tiltAbout(still.local[1].rotation, glm::vec3(1.0f, 0.0f, 0.0f)) == Approx(0.0f).margin(1e-3));
    CHECK(res == scene::LayerResolution::Applied); // it did its job; the answer was nothing

    // §63: disableable by weight, like every other layer.
    const scene::Skeleton sk = walkerRig();
    const std::vector<scene::AnimationClip> clips = travellingClip();
    scene::PoseLayer layer = leanLayer();
    layer.bodyAcceleration = glm::vec3(0.0f, 0.0f, 2.0f);
    layer.weight = 0.5f;
    scene::PoseLayerStack stack;
    REQUIRE(stack.bind({layer}, sk, clips).empty());
    scene::Pose pose;
    scene::setRestPose(sk, pose);
    stack.apply(sk, clips, 0.0, pose);
    const float half = tiltAbout(pose.local[1].rotation, glm::vec3(1.0f, 0.0f, 0.0f));
    const scene::Pose full = leanAt(glm::vec3(0.0f, 0.0f, 2.0f), 0.0f);
    const float whole = tiltAbout(full.local[1].rotation, glm::vec3(1.0f, 0.0f, 0.0f));
    INFO("half weight " << half << ", full " << whole);
    CHECK(half == Approx(whole * 0.5f).margin(0.1f));
}

// ---- Foot planting and release (Phase B §14/§15) -----------------------------------------------

namespace {

// A leg whose three joints are an ordinary chain, so the solve is not the thing under test here.
scene::Skeleton legRig() {
    scene::Skeleton sk;
    sk.name = "leg";
    sk.joints.push_back(scene::Joint{"rig", -1, scene::Transform{}});
    scene::Transform hip;
    hip.position = glm::vec3(0.0f, 1.0f, 0.0f);
    sk.joints.push_back(scene::Joint{"hip", 0, hip});
    // **The knee is bent at rest, and that is load-bearing for the fixture.** A leg that is
    // straight at rest has zero slack, so any horizontal lock offset is already out of reach and
    // the solver clamps -- the first version of this rig measured the clamp and reported that the
    // lock did nothing. Two 0.527 segments spanning 1.0 leave 0.055 of slack, which a 0.2 offset
    // fits inside (1.02 < 1.055).
    scene::Transform knee;
    knee.position = glm::vec3(0.0f, -0.5f, 0.15f);
    sk.joints.push_back(scene::Joint{"knee", 1, knee});
    scene::Transform foot;
    foot.position = glm::vec3(0.0f, -0.5f, -0.15f);
    sk.joints.push_back(scene::Joint{"foot", 2, foot});
    sk.palette = {0, 1, 2, 3};
    sk.inverseBind.assign(4, glm::mat4(1.0f));
    return sk;
}

scene::PoseLayer lockedFoot(float lock) {
    scene::PoseLayer layer;
    layer.name = "foot";
    layer.kind = scene::PoseLayerKind::Foot;
    layer.drive = scene::PoseLayerDrive::Manual;
    layer.chainRoot = "hip";
    layer.chainMid = "knee";
    layer.chainTip = "foot";
    layer.hasGround = true;
    layer.groundPoint = glm::vec3(0.0f, 0.0f, 0.0f);
    layer.groundNormal = glm::vec3(0.0f, 1.0f, 0.0f);
    layer.footLock = lock;
    layer.lockBlendSeconds = 0.05f;
    layer.weight = 1.0f;
    return layer;
}

// Where the foot ends up, in the rig's own frame, for a given moment of a contact span.
glm::vec3 footAfter(float lock, const glm::vec3& velocity, float elapsed, float remaining) {
    const scene::Skeleton sk = legRig();
    const std::vector<scene::AnimationClip> clips;
    scene::PoseLayer layer = lockedFoot(lock);
    layer.inContact = true;
    layer.bodyVelocity = velocity;
    layer.contactElapsed = elapsed;
    layer.contactRemaining = remaining;
    scene::PoseLayerStack stack;
    const std::vector<std::string> problems = stack.bind({layer}, sk, clips);
    INFO((problems.empty() ? std::string("none") : problems.front()));
    REQUIRE(problems.empty());
    scene::Pose pose;
    scene::setRestPose(sk, pose);
    stack.apply(sk, clips, 0.0, pose);
    std::vector<glm::mat4> model;
    scene::poseToModel(sk, pose, model);
    return glm::vec3(model[3][3]);
}

} // namespace

TEST_CASE("a planted foot slides backwards in the body's frame, which is standing still in the world",
          "[footlock][layers]") {
    // §14. The whole mechanism in one assertion. The body travels +Z at 1 m/s; in its own frame a
    // foot that is standing still in the world must move -Z at 1 m/s. After 0.2 s of contact the
    // held foot is 0.2 behind where the unheld one would be.
    const glm::vec3 v(0.0f, 0.0f, 1.0f);
    const glm::vec3 unheld = footAfter(0.0f, v, 0.2f, 0.2f);
    const glm::vec3 held = footAfter(1.0f, v, 0.2f, 0.2f);
    INFO("unheld z " << unheld.z << ", held z " << held.z);
    CHECK(held.z == Approx(unheld.z - 0.2f).margin(0.01f));
    // And the height is the ground's answer, untouched: holding it would lift a foot off a slope
    // it is walking down.
    CHECK(held.y == Approx(unheld.y).margin(1e-4));
}

TEST_CASE("the lock eases in and out rather than switching", "[footlock][layers]") {
    // §15, named in the spec as the failure to avoid: "foot locked -> suddenly teleports". Both
    // edges ease over `lockBlendSeconds`, and the ease is over the time to the edge rather than
    // over the span's length, so a long stance and a short one release identically.
    const glm::vec3 v(0.0f, 0.0f, 1.0f);
    const float atEntry = footAfter(1.0f, v, 0.0f, 0.4f).z;      // the instant contact begins
    const float midway = footAfter(1.0f, v, 0.2f, 0.2f).z;       // fully held
    const float atRelease = footAfter(1.0f, v, 0.4f, 0.0f).z;    // the instant it ends
    const float free = footAfter(0.0f, v, 0.2f, 0.2f).z;
    INFO("entry " << atEntry << " mid " << midway << " release " << atRelease << " free " << free);
    // At both edges the hold is zero, so the foot is exactly where the animation put it -- no step
    // to teleport across.
    CHECK(atEntry == Approx(free).margin(1e-3));
    CHECK(atRelease == Approx(free).margin(1e-3));
    // And in the middle it is fully held.
    CHECK(midway < free - 0.15f);
}

TEST_CASE("the lock's drift under acceleration is 0.5*a*t^2, measured", "[footlock][layers]") {
    // **The cost of deriving the anchor instead of remembering it, stated as a magnitude**
    // (testing.md #20). The derivation assumes the body's speed over the stance is the speed it
    // has now; under acceleration that is wrong by exactly `0.5*a*t^2`, and the question is not
    // "does it drift" but "by how much, and does that read on screen".
    //
    // Integrated here rather than reasoned about: the body accelerates from rest at a m/s^2 and
    // the test compares where the lock holds the foot against where a perfect world-fixed anchor
    // would.
    const float dt = 1.0f / 60.0f;
    for (const float accel : {1.0f, 2.0f, 4.0f}) {
        float bodyZ = 0.0f;
        float speed = 0.0f;
        float elapsed = 0.0f;
        float worstDrift = 0.0f;
        const float stance = 0.3f;
        // Where the foot is in the world at the instant contact begins.
        const float anchorWorld = bodyZ + footAfter(1.0f, glm::vec3(0.0f), 0.0f, stance).z;
        while (elapsed < stance) {
            speed += accel * dt;
            bodyZ += speed * dt;
            elapsed += dt;
            const glm::vec3 v(0.0f, 0.0f, speed);
            const float localZ = footAfter(1.0f, v, elapsed, stance - elapsed).z;
            const float worldZ = bodyZ + localZ;
            worstDrift = std::max(worstDrift, std::abs(worldZ - anchorWorld));
        }
        const float predicted = 0.5f * accel * stance * stance;
        INFO("accel " << accel << " m/s^2: worst drift " << worstDrift << " m, 0.5*a*t^2 = "
                      << predicted);
        // The prediction is a magnitude and it is checked as one. The edge ease makes the measured
        // value a little under the closed form, which is the ease doing its job.
        CHECK(worstDrift < predicted * 1.15f);
        CHECK(worstDrift > predicted * 0.35f);
    }
}

// ---- ADR-987: the stance lock ------------------------------------------------------------------

namespace {

// One leg under a stance lock, stepped frame by frame: the stack keeps what it held between frames, which is
// the thing under test. The clip leaves the foot at the rig's origin throughout, so wherever the foot comes
// out is the lock's doing.
struct StanceLeg {
    scene::Skeleton sk = legRig();
    std::vector<scene::AnimationClip> clips;
    scene::PoseLayerStack stack;

    StanceLeg() {
        scene::PoseLayer layer = lockedFoot(1.0f);
        layer.footLockMode = scene::FootLockMode::Stance;
        REQUIRE(stack.bind({layer}, sk, clips).empty());
    }

    // The foot in the rig's model space, after one posed frame at `now`.
    glm::vec3 step(double now, bool inContact, int span, float elapsed, float remaining, const glm::mat4& toWorld) {
        scene::PoseLayer& layer = stack.layers().front();
        layer.inContact = inContact;
        layer.contactSpan = span;
        layer.contactElapsed = elapsed;
        layer.contactRemaining = remaining;
        layer.modelToWorld = toWorld;
        scene::Pose pose;
        scene::setRestPose(sk, pose);
        stack.apply(sk, clips, now, pose);
        std::vector<glm::mat4> model;
        scene::poseToModel(sk, pose, model);
        return glm::vec3(model[3][3]);
    }
};

glm::mat4 bodyAt(float z, float yaw) {
    return glm::rotate(glm::translate(glm::mat4(1.0f), glm::vec3(0.0f, 0.0f, z)), yaw, glm::vec3(0.0f, 1.0f, 0.0f));
}

glm::vec3 inWorld(const glm::mat4& toWorld, const glm::vec3& p) { return glm::vec3(toWorld * glm::vec4(p, 1.0f)); }

} // namespace

TEST_CASE("a stance lock holds the foot where it landed in the world, the body walking and turning over it",
          "[footlock][layers][adr987]") {
    StanceLeg leg;
    // Touchdown: the foot is where the clip has it.
    const glm::mat4 w0 = bodyAt(0.0f, 0.0f);
    CHECK(glm::length(leg.step(0.0, true, 0, 0.0f, 0.5f, w0)) < 1e-4f);
    // The body walks on 0.05, then 0.1 and turns 0.1 rad -- the turn a derived anchor could not know
    // about -- then stands and keeps turning. The foot stays put in the world, at the clip's height.
    const glm::mat4 bodies[] = {bodyAt(0.05f, 0.0f), bodyAt(0.1f, 0.1f), bodyAt(0.1f, 0.2f)};
    for (int k = 0; k < 3; ++k) {
        const glm::mat4& w = bodies[k];
        const glm::vec3 foot = leg.step((k + 1) / 60.0, true, 0, 0.05f * static_cast<float>(k + 1), 0.4f, w);
        const glm::vec3 world = inWorld(w, foot);
        INFO("frame " << k + 1 << ": foot in the world (" << world.x << ", " << world.y << ", " << world.z << ")");
        CHECK(glm::length(glm::vec2(world.x, world.z)) < 2e-3f);
        CHECK(foot.y == Approx(0.0f).margin(2e-3));
    }
}

TEST_CASE("outside its contact span a stance lock leaves the foot to the clip", "[footlock][layers][adr987]") {
    // The swing is the clip's, lift and all: the whole reason a walk is not locked like ADR-557's idle.
    StanceLeg leg;
    (void)leg.step(0.0, true, 0, 0.0f, 0.5f, bodyAt(0.0f, 0.0f));
    const glm::vec3 foot = leg.step(1.0 / 60.0, false, -1, 0.0f, 0.0f, bodyAt(0.3f, 0.2f));
    CHECK(glm::length(foot) < 1e-5f);
}

TEST_CASE("a stance lock hands the foot back to the clip over its release", "[footlock][layers][adr987]") {
    // Held until the last 30% of the span; at lift-off the clip's again, with no step to teleport across;
    // half way through the release between the two.
    StanceLeg leg;
    (void)leg.step(0.0, true, 0, 0.0f, 1.0f, bodyAt(0.0f, 0.0f));
    const float held = leg.step(0.1, true, 0, 0.6f, 0.4f, bodyAt(0.06f, 0.0f)).z;    // 60% through
    const float mid = leg.step(0.2, true, 0, 0.85f, 0.15f, bodyAt(0.06f, 0.0f)).z;   // half way through the release
    const float lifted = leg.step(0.3, true, 0, 1.0f, 0.0f, bodyAt(0.06f, 0.0f)).z;  // at lift-off
    INFO("held " << held << " mid " << mid << " lifted " << lifted);
    CHECK(held == Approx(-0.06f).margin(2e-3));
    CHECK(mid == Approx(-0.03f).margin(2e-3));
    CHECK(lifted == Approx(0.0f).margin(1e-4));
}

TEST_CASE("what a stance lock held is trusted only by the next frame of the same stance",
          "[footlock][layers][adr987]") {
    // Each of these arrives at a frame the held point does not belong to, and must start holding from the
    // clip's own foot there -- never from a point a seek or a cull abolished (ADR-557's objection to memory).
    const auto fresh = [](double now, int span, float elapsed) {
        StanceLeg leg;
        (void)leg.step(1.0, true, 0, 0.1f, 0.4f, bodyAt(0.0f, 0.0f));
        (void)leg.step(1.0 + (1.0 / 60.0), true, 0, 0.12f, 0.38f, bodyAt(0.04f, 0.0f)); // held: foot 0.04 back
        return leg.step(now, true, span, elapsed, 0.3f, bodyAt(0.2f, 0.3f));
    };
    SECTION("the control: the next frame of the same stance holds") {
        const glm::vec3 foot = fresh(1.0 + (2.0 / 60.0), 0, 0.14f);
        CHECK(glm::length(inWorld(bodyAt(0.2f, 0.3f), foot) - glm::vec3(0.0f, foot.y, 0.0f)) < 2e-3f);
        CHECK(glm::length(foot) > 0.15f);
    }
    SECTION("a seek back") { CHECK(glm::length(fresh(0.5, 0, 0.14f)) < 1e-4f); }
    SECTION("a cull, or a seek on") { CHECK(glm::length(fresh(1.0 + scene::kStanceGap + 0.05, 0, 0.14f)) < 1e-4f); }
    SECTION("the next stance") { CHECK(glm::length(fresh(1.0 + (2.0 / 60.0), 1, 0.01f)) < 1e-4f); }
    SECTION("the same span, begun again") { CHECK(glm::length(fresh(1.0 + (2.0 / 60.0), 0, 0.01f)) < 1e-4f); }
}

// ---- ADR-988: a planted foot keeps the clip's swing ----------------------------------------------

namespace {

struct Planted {
    glm::vec3 foot;
    float soleDegrees; // the foot's up from the model's up
};

// The leg with the hip swung forward (the foot in the air, as a swing has it) and the foot itself turned by
// `roll` about X (a heel the clip raises), planted by a ground layer on the flat keeping `keepSwing` of it.
Planted plantedSwing(float hipSwing, float roll, float keepSwing) {
    const scene::Skeleton sk = legRig();
    const std::vector<scene::AnimationClip> clips;
    scene::PoseLayer layer = lockedFoot(0.0f);
    layer.keepSwing = keepSwing;
    scene::PoseLayerStack stack;
    REQUIRE(stack.bind({layer}, sk, clips).empty());
    scene::Pose pose;
    scene::setRestPose(sk, pose);
    pose.local[1].rotation = glm::angleAxis(hipSwing, glm::vec3(1.0f, 0.0f, 0.0f));
    pose.local[3].rotation = glm::angleAxis(roll, glm::vec3(1.0f, 0.0f, 0.0f));
    stack.apply(sk, clips, 0.0, pose);
    std::vector<glm::mat4> model;
    scene::poseToModel(sk, pose, model);
    const glm::vec3 up = glm::normalize(glm::mat3(model[3]) * glm::vec3(0.0f, 1.0f, 0.0f));
    return {glm::vec3(model[3][3]), glm::degrees(std::acos(std::clamp(up.y, -1.0f, 1.0f)))};
}

// Where the clip alone has the foot, for the same swing.
glm::vec3 clipFoot(float hipSwing) {
    const scene::Skeleton sk = legRig();
    scene::Pose pose;
    scene::setRestPose(sk, pose);
    pose.local[1].rotation = glm::angleAxis(hipSwing, glm::vec3(1.0f, 0.0f, 0.0f));
    std::vector<glm::mat4> model;
    scene::poseToModel(sk, pose, model);
    return glm::vec3(model[3][3]);
}

} // namespace

TEST_CASE("a ground layer keeps the clip's foot in the air when asked", "[layers][foot][adr988]") {
    const float swing = -0.3f; // the hip swung forward: the foot comes up off the ground, still in reach of it
    const glm::vec3 clip = clipFoot(swing);
    INFO("the clip's foot (" << clip.x << ", " << clip.y << ", " << clip.z << ")");
    REQUIRE(clip.y > 0.03f);

    // The control, and every scene before this: planted at its standing height, the swing flattened away.
    const Planted flattened = plantedSwing(swing, 0.5f, 0.0f);
    CHECK(flattened.foot.y == Approx(0.0f).margin(2e-3));
    CHECK(flattened.soleDegrees < 1.0f); // and the heel the clip raised laid flat

    // Kept: the clip's height above where it stands, and its sole's own turn, on the flat.
    const Planted kept = plantedSwing(swing, 0.5f, 1.0f);
    CHECK(kept.foot.y == Approx(clip.y).margin(2e-3));
    CHECK(kept.foot.z == Approx(clip.z).margin(2e-3));
    CHECK(kept.soleDegrees == Approx(glm::degrees(0.5f + swing)).margin(0.5));

    // Half of it is half the lift.
    const Planted half = plantedSwing(swing, 0.0f, 0.5f);
    CHECK(half.foot.y == Approx(0.5f * clip.y).margin(3e-3));
}

TEST_CASE("a kept swing keeps the toes out of the ground", "[layers][foot][adr988]") {
    // The leg with a toe 0.2 ahead of the ankle and 0.02 above the ground at rest, and the foot pitched 30
    // degrees toe-down (a clip pointing its toes at lift-off) at an ankle the plant holds at its standing
    // height -- so the toe is 0.08 under the ground unless the floor turns the foot up.
    scene::Skeleton sk = legRig();
    scene::Transform toe;
    toe.position = glm::vec3(0.0f, 0.02f, 0.2f);
    sk.joints.push_back(scene::Joint{"toe", 3, toe});
    sk.palette.push_back(4);
    sk.inverseBind.push_back(glm::mat4(1.0f));
    const std::vector<scene::AnimationClip> clips;
    const auto run = [&](const char* toeName) {
        scene::PoseLayer layer = lockedFoot(0.0f);
        layer.keepSwing = 1.0f;
        layer.toeJoint = toeName;
        scene::PoseLayerStack stack;
        REQUIRE(stack.bind({layer}, sk, clips).empty());
        scene::Pose pose;
        scene::setRestPose(sk, pose);
        pose.local[3].rotation = glm::angleAxis(0.5236f, glm::vec3(1.0f, 0.0f, 0.0f)); // toe down
        stack.apply(sk, clips, 0.0, pose);
        std::vector<glm::mat4> model;
        scene::poseToModel(sk, pose, model);
        return std::make_pair(glm::vec3(model[3][3]), glm::vec3(model[4][3]));
    };
    const auto [ankleWithout, toeWithout] = run("");
    INFO("without the floor: toe at " << toeWithout.y);
    CHECK(toeWithout.y < -0.05f); // THE CONTROL: the clip's toes, into the ground
    const auto [ankle, toeAt] = run("toe");
    INFO("with it: toe at " << toeAt.y);
    CHECK(toeAt.y == Approx(0.02f).margin(1e-3));        // on the ground, at its own standing height
    CHECK(glm::length(ankle - ankleWithout) < 1e-5f);   // and the ankle has not moved
}

TEST_CASE("a foot standing where it stands is planted the same either way", "[layers][foot][adr988]") {
    // A stance foot is at its standing height and flat in the clip, so keeping the swing changes nothing.
    const Planted before = plantedSwing(0.0f, 0.0f, 0.0f);
    const Planted after = plantedSwing(0.0f, 0.0f, 1.0f);
    CHECK(glm::length(before.foot - after.foot) < 1e-5f);
    CHECK(std::abs(before.soleDegrees - after.soleDegrees) < 1e-3f);
}

TEST_CASE("an unlocked foot is the behaviour every scene had before", "[footlock][layers]") {
    // ADR-182's control. `footLock` defaults to 0, and at 0 the layer does exactly what it did
    // before this stage: plants on the ground under it and travels with the body.
    const scene::PoseLayer plain = lockedFoot(0.0f);
    CHECK(plain.footLock == 0.0f);
    const glm::vec3 v(0.0f, 0.0f, 2.0f);
    CHECK(footAfter(0.0f, v, 0.25f, 0.25f).z == Approx(footAfter(0.0f, glm::vec3(0.0f), 0.0f, 0.5f).z).margin(1e-4));
}

// ADR-829, on the film the owner watched. Rook turns in place at 3.03 s and walks off at 3.30 s. The
// stride warp used to switch on as he began to move -- on the in-place turn clip, pivoting its
// vertical term on the hips -- and both feet left the ground in one posed frame (0.12 model units up,
// 0.15 across), then the IK clamped. Measured on the final pose at the rig's own 30 Hz grid.
#include "app/engine.hpp"
#include "scene/composition.hpp"
#include "scene/detail_limits.hpp"
#include <filesystem>

TEST_CASE("Rook's feet stay on the ground through the turn at 3 s", "[stride][layers][glowmere][benchmark]") {
    const std::filesystem::path project =
        std::filesystem::path(AVGEN_SOURCE_DIR) / "tests" / "fixtures" / "landscape" / "glowmere-valley-2-multicam.json";
    if (!std::filesystem::exists(std::filesystem::path(AVGEN_SOURCE_DIR) / "assets" / "aliens" / "alien-scout.glb")) {
        SKIP("Glowmere assets are not present");
    }
    app::Engine engine(app::EngineMode::Offline);
    REQUIRE(engine.loadProject(project).has_value());
    engine.setDetailLimits(scene::DetailLimits::unlimited());
    const scene::CompositionNode* node = engine.composition()->findNode("rook");
    REQUIRE(node != nullptr);
    float worstHeight = 0.0f;
    float worstMove = 0.0f;
    double at = 0.0;
    std::optional<std::pair<glm::vec3, glm::vec3>> last;
    double lastPosed = -1.0;
    for (int i = 0; i <= 60 * 4; ++i) {
        engine.update(FrameTime{i / 60.0, i == 0 ? 0.0 : 1.0 / 60.0, static_cast<std::uint64_t>(i)});
        const scene::SkinnedRig& rig = engine.composition()->scene().rigs.at(node->rigs.front());
        if (i < 60 * 2.8 || rig.paletteTime == lastPosed) {
            continue; // before the window, or a frame the 30 Hz rig was not re-posed on
        }
        lastPosed = rig.paletteTime;
        std::vector<glm::mat4> model;
        scene::poseToModel(rig.skeleton, rig.pose, model);
        const glm::vec3 l(model[static_cast<std::size_t>(rig.skeleton.find("foot.l"))][3]);
        const glm::vec3 r(model[static_cast<std::size_t>(rig.skeleton.find("foot.r"))][3]);
        if (last) {
            const float h = std::max(std::abs(l.y - last->first.y), std::abs(r.y - last->second.y));
            const float m = std::max(glm::length(l - last->first), glm::length(r - last->second));
            if (h > worstHeight) {
                worstHeight = h;
                at = i / 60.0;
            }
            if (i <= 60 * 3.5) {
                worstMove = std::max(worstMove, m); // the turn and the first steps; later is full-speed walking
            }
        }
        last = std::pair{l, r};
    }
    INFO("worst foot-height step " << worstHeight << " at " << at << " s; worst foot move " << worstMove);
    // A walk starting from a stand moves a foot ~0.04 per posed frame and lifts it ~0.01; the defect
    // lifted both 0.12 and moved them 0.15 in one.
    CHECK(worstHeight < 0.03f);
    CHECK(worstMove < 0.06f);
}
