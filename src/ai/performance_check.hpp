#pragma once

// What a finished performance is measured for (ADR-3282): faults a person would see and no taste would forgive. Read off the file
// the engine plays, with the engine's own loader, so it judges what will be on the screen and not what Blender meant.
//
// It reads joints and skin and nothing else. A take with no findings is not a good performance, only one with nothing broken.

#include "core/error.hpp"

#include <glm/glm.hpp>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <map>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace avgen::ai {

// What the run that made the take wrote beside it, read as untrusted text (`readMadeFile`).
struct MadeTake {
    struct PathPoint {
        double time = 0.0;
        glm::vec2 at{0.0f}; // the model's own axes: x, z
        float turn = 0.0f;  // degrees about +Y
    };
    struct Stand {
        std::string joint;
        double from = 0.0;
        double to = 0.0;
    };
    struct Reach {
        std::string joint;
        std::string side;
        double at = 0.0;
        int frame = 0;
        glm::vec3 point{0.0f};
    };
    struct Look { // what the head was turned to: a place in the body's own space on that frame
        std::string joint;
        std::string what;
        double at = 0.0;
        int frame = 0;
        glm::vec3 point{0.0f};
    };
    std::string clip;
    double fps = 30.0;
    int frames = 0;
    double seconds = 0.0;
    float facing = 0.0f; // the model's own, degrees about +Y from +Z
    float unit = 1.0f;   // metres of this body to one of a body with 0.9 m legs
    std::vector<PathPoint> path; // empty: it stays where it is
    std::vector<Stand> stands;
    std::vector<Reach> reaches;
    std::vector<Look> looks;
    std::map<std::string, std::vector<float>> face; // by shape, a weight a frame
    std::map<std::string, std::vector<std::string>> feet; // "L" and "R": the ankle, and the ball where there is one
    std::map<std::string, std::vector<glm::vec3>> joints; // by name, a place a frame
    std::vector<std::pair<std::string, std::string>> limbs;
};
[[nodiscard]] Result<MadeTake> readMadeTake(const nlohmann::json& doc);

struct PerformanceFinding {
    std::string code;   // foot_slide, foot_moves, turn, jump, shake, inside, behind, stretch, floor, reach, gaze, face, loop, length, engine, meet, through, hand_rest, hand_out, hand_early
    std::string what;   // for a person, with the numbers
    double at = 0.0;    // the second of the worst of it
    std::string joint;
    [[nodiscard]] nlohmann::json toJson() const;
};

struct PerformanceReport {
    std::vector<PerformanceFinding> findings;
    std::vector<std::string> notes; // worth a look, and perhaps meant
    nlohmann::json measured = nlohmann::json::object();
    [[nodiscard]] nlohmann::json toJson() const;
};

// What a performance means to do that would be a fault in one that did not.
struct Meant {
    std::vector<double> strikes;                     // seconds of a sudden move
    std::vector<std::pair<double, double>> trembles; // stretches it shakes on purpose
    bool loop = false;                               // it is to repeat
};
[[nodiscard]] Result<PerformanceReport> checkTake(const std::filesystem::path& glb, const MadeTake& made, const Meant& meant);

// An arm that goes into the body it hangs on (ADR-3289): the deepest of it, for each arm and each part of the body it goes into.
struct BodyPart {
    std::string name;                // for a person: "the left hand"
    std::vector<std::string> joints; // whose skin it is
    float gives = 0.060f;            // metres, of a body with 0.9 m legs: how deep fur and sleeves may go into this part. A leg gives less (ADR-3388)
    float sleeve = 1.0f;             // how much more of that this arm's part may, for the cloth it has on
};
struct Inside {
    std::string part;
    std::string in;
    std::string joint;
    float depth = 0.0f; // metres
    double at = 0.0;
    float gives = 0.060f;  // deeper than this is a fault, and where it is less than that only with a good part of the hand in there
    bool through = false;  // in a leg: it is a fault, ...
    double from = 0.0;     // ... from here ...
    double to = 0.0;       // ... to here
};
// `known`: every joint with a part to play. Skin on another joint, a twist bone's say, then counts as that of the nearest of them above it; without
// `known` it is nobody's.
[[nodiscard]] Result<std::vector<Inside>> measureInside(const std::filesystem::path& glb, const MadeTake& made, const std::vector<std::string>& skin,
                                                        std::span<const BodyPart> arms, std::span<const BodyPart> body,
                                                        const std::vector<std::string>& known = {});
// Adds what of it a person would see.
void findInside(PerformanceReport& report, const MadeTake& made, std::span<const Inside> found);

// A hand that hangs behind its own leg or through it, or between the two (ADR-3299): it is no fault to `measureInside`, since a hand is thin.
struct HandAndLeg {
    BodyPart hand;
    BodyPart thigh; // the first joint is the hip
    std::string knee;
    std::string otherHip;
    bool left = true;
};
struct Behind { // a stretch with much of the hand there
    std::string part;
    std::string in;
    std::string joint;
    double from = 0.0;
    double to = 0.0;
};
[[nodiscard]] Result<std::vector<Behind>> measureBehind(const std::filesystem::path& glb, const MadeTake& made, const std::vector<std::string>& skin,
                                                        std::span<const HandAndLeg> sides, const std::vector<std::string>& known = {});
// Adds what of it a person would see.
void findBehind(PerformanceReport& report, std::span<const Behind> found);

// How each arm turns and bends, counted as an arm counts it (ADR-3291): the forearm's turn is 0 with the thumb up and the elbow bent, above 0 with
// the palm turned up, below 0 turned down.
struct ArmJoints {
    std::string side; // "L" or "R"
    std::string upper;
    std::string lower;
    std::string hand;
    std::string index; // the first joints of the fingers; empty: the palm is read from how the arm hangs at rest
    std::string middle;
    std::string pinky;
    std::string chest;
};
struct ArmMotion {
    std::string side;
    std::string joint;             // the forearm's
    std::vector<float> turn;       // degrees, a value a frame; empty: it cannot be read
    std::vector<float> wrist;      // between the hand and the forearm
    std::vector<float> bend;       // of the elbow; below 0 it bends the wrong way
    std::vector<float> swing;      // the elbow round the line from shoulder to wrist, since the frame before, as the chest sees it
    std::vector<glm::vec3> reach;  // the wrist from the shoulder, as the chest sees it: out, up, forward
    float length = 0.0f;           // of the arm, metres
};
[[nodiscard]] Result<std::vector<ArmMotion>> measureArms(const std::filesystem::path& glb, const MadeTake& made, std::span<const ArmJoints> arms);
// Adds what no arm can do: a turn or a bend past where they end, an elbow flung round, and two arms that part between two poses they share.
void findArms(PerformanceReport& report, const MadeTake& made, std::span<const ArmMotion> arms);

// How much a head's turning on its chest changes from one frame to the next, and adds it when no neck does that (ADR-3292). A strike excuses nothing:
// a head that nods with stamps is where a one-frame step hides.
[[nodiscard]] Result<void> findHead(PerformanceReport& report, const std::filesystem::path& glb, const MadeTake& made, const std::string& head, const std::string& chest);

// Points out a hand that goes a real way while head, chest and hips stand still (ADR-3387): nothing is broken, and it looks like a machine. A note and
// never a finding, since a robot or a body that holds its breath may be meant. `hands`: each with its joint. `meant`:
// from which second to which the performance itself asks for that; a hand that sets off then is left alone.
struct TrunkJoints {
    std::string hips;
    std::string chest;
    std::string head;
};
[[nodiscard]] Result<void> findStillBody(PerformanceReport& report, const std::filesystem::path& glb, const MadeTake& made, std::span<const BodyPart> hands,
                                         const TrunkJoints& trunk, std::span<const std::pair<double, double>> meant = {});

// The largest distance, in millimetres, between a joint of `clip` in `a` and the same joint of it in `b`, over every frame.
// Joints are matched by name; one only one file has is an error, and so is a face whose shapes or weights differ.
[[nodiscard]] Result<double> compareClips(const std::filesystem::path& a, const std::filesystem::path& b, const std::string& clip, double fps);

// Two hands that were to meet, on the skins the engine draws (ADR-3285).
struct Palm {
    std::filesystem::path glb;
    const MadeTake* made = nullptr;
    std::string joint;               // the hand
    std::vector<std::string> joints; // the hand and its fingers
    std::vector<std::string> skin;   // the meshes that are skin, not fur; empty: all
    glm::vec2 at{0.0f};              // where the model stands: x, z
    float turn = 0.0f;               // the node's, degrees about +Y
    float scale = 1.0f;
    std::vector<std::string> known;  // as in `measureInside`
};
struct PalmMeeting {
    struct Moment {
        double at = 0.0;
        float apart = 0.0f;  // metres between the nearest places of the two skins
        float inside = 0.0f; // how deep one is in the other
        float moved = 0.0f;  // on a box: the hand, from where it was as the meeting began
    };
    std::vector<Moment> moments;
    glm::vec3 first{0.0f};  // where the first hand touches as it begins, in its joint's own space
    glm::vec3 second{0.0f};
    float height = 1.0f;    // the smaller body's
};
[[nodiscard]] Result<PalmMeeting> measurePalms(const Palm& first, const Palm& second, double from, double to);

// A box on the stage (ADR-3287): what a hand can rest on.
struct StageBox {
    glm::vec2 at{0.0f};   // its middle: x, z
    glm::vec3 size{1.0f}; // wide (x), high, deep (z)
    float up = 0.0f;      // its underside over the floor
    float turn = 0.0f;    // degrees about +Y
    // A thing that is caught gives way: from its place by `gives`, fast at first and slowing to a stop (ADR-3257).
    glm::vec3 gives{0.0f};
    double givesFrom = 0.0;
    double givesTo = 0.0;
    [[nodiscard]] glm::vec3 gone(double t) const;
};
// The same for a hand and a box, and how far the hand moves on it from where it first lay. `second` is a place on the stage.
[[nodiscard]] Result<PalmMeeting> measurePalm(const Palm& hand, const StageBox& box, double from, double to);
// How deep the whole skin goes into the box, over the clip (`body.joints` is not looked at).
[[nodiscard]] Result<PalmMeeting::Moment> measureThrough(const Palm& body, const StageBox& box);
// How far apart, or into each other, two palms may be and still look as if they touch: the same as the scene's own contact log uses.
[[nodiscard]] float palmReach(float height);

// A hand that rests on something (ADR-3422): on the upper side of a thigh that is about level, or on top of a thing of the stage. Read off the skins, so
// it finds a rest in a clip as well as in a pose.
struct HandAtRest {
    std::string side;               // "L" or "R"
    BodyPart hand;                  // the hand and its fingers without the thumb; the first joint is the hand
    std::vector<std::string> thumb; // may be none
    std::string index;              // the first joints of the fingers, as in ArmJoints
    std::string middle;
    std::string pinky;
    std::vector<std::pair<double, double>> meant; // when the performance itself asks for a hand that does not lie flat
};
struct RestLeg {
    BodyPart thigh; // the first joint is the hip
    std::string knee;
    std::string side;
};
struct HandRest {
    std::string hand; // "the left hand"
    std::string on;
    std::string joint;
    double from = 0.0;
    double to = 0.0;
    float palm = 0.0f;    // metres of air under the palm, the least there is; below 0 it is in
    float fingers = 0.0f; // the same under the outer part of the fingers
    float thumb = 0.0f;
    float tilt = 0.0f;    // degrees between where the palm looks and the surface
    float outward = 0.0f; // degrees the fingers point away from the middle of the body, from straight ahead; on its own leg only
    float offLeg = 0.0f;  // the same from the way the thigh goes
    bool ownLeg = false;
    bool seated = false; // a body that stands bent over props itself with the fingers outward, as one does
};
[[nodiscard]] Result<std::vector<HandRest>> measureRests(const Palm& body, std::span<const HandAtRest> hands, std::span<const RestLeg> legs,
                                                         std::span<const std::pair<std::string, StageBox>> things);
// Adds what of it a person would see: a hand on its thumb, its edge or its fingertips, and fingers that point out from the leg.
void findRests(PerformanceReport& report, const MadeTake& made, std::span<const HandRest> found);

// A hand low beside a body that sits down holds it up. Adds one that comes up before the hips are down and at rest (ADR-3422).
[[nodiscard]] Result<void> findEarlyHands(PerformanceReport& report, const std::filesystem::path& glb, const MadeTake& made, std::span<const HandAtRest> hands,
                                          std::span<const RestLeg> legs);

// The clips of a file and their lengths, as the engine reads them.
[[nodiscard]] Result<std::map<std::string, double>> clipLengths(const std::filesystem::path& glb);

} // namespace avgen::ai
