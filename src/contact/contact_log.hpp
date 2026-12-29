#pragma once

// What touched what (ADR-3231). One stream, written by the detectors in this folder and read by everything that
// answers a contact: a detector knows no reader, and a reader never calls a detector.
//
// It is written only by a simulation step -- a played frame or a replayed one, the same function for both -- so the
// log at second t is a function of t. A seek carries it in its checkpoints: records live in shared chunks, a
// snapshot shares them, and a record written to after a snapshot was taken is copied first.

#include "core/chunked_list.hpp"

#include <glm/glm.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::contact {

enum class Kind : std::uint8_t {
    Foot,    // a foot, hoof or paw taking weight
    Hand,    // a hand reaching or holding (the interactions write these)
    Body,    // a body against a plant or another body
    Object,  // a moving thing that was already resting, or came to rest without falling
    Landing, // a moving thing coming down on the ground
};
enum class State : std::uint8_t {
    Touched,
    NearMiss,      // it should have touched and did not: `gap` says by how much
    AttemptFailed, // it was asked to touch and could not: `reason` says why
};
enum class Origin : std::uint8_t { Detected, Interaction, Authored };
enum class With : std::uint8_t { Ground, Water, Plant, Character, Object };
enum class Reason : std::uint8_t {
    None,
    AboveGround,
    LegAtFullReach,
    NoGround,
    NotThere,    // a planned contact (ADR-3284): one of the two is not in the scene at that second
    OutOfReach,  // planned, and the two were too far apart
    NotMeasured, // planned, and the scene may have moved the hand after the clip placed it
};

[[nodiscard]] const char* kindName(Kind kind);
[[nodiscard]] const char* stateName(State state);
[[nodiscard]] const char* originName(Origin origin);
[[nodiscard]] const char* withName(With with);
[[nodiscard]] const char* reasonName(Reason reason);
[[nodiscard]] bool kindFromName(std::string_view name, Kind& out);
[[nodiscard]] bool withFromName(std::string_view name, With& out);

using NameId = std::uint32_t; // into ContactLog::name
inline constexpr NameId kNoName = 0;
inline constexpr double kOpen = 1.0e30; // the `end` of a contact that has not ended

struct Record {
    double begin = 0.0; // seconds; between two steps where the detector can say when
    double end = kOpen;
    NameId entity = kNoName;  // who touched
    NameId part = kNoName;    // with what: a joint, "body"
    NameId other = kNoName;   // what was touched: a node's or an entity's name, or "ground"
    NameId surface = kNoName; // what that is made of
    std::uint32_t ordinal = 0; // counts this entity's contacts with this part, from 1
    std::int32_t instance = -1; // which copy, when `other` is a scatter or an instanced node
    glm::vec3 point{0.0f};    // world, on the thing touched
    glm::vec3 normal{0.0f, 1.0f, 0.0f};
    glm::vec3 direction{0.0f, 0.0f, 1.0f}; // the way the toucher faced or travelled, level
    float speed = 0.0f;       // metres a second into the thing touched as it began
    float intensity = 0.0f;   // 0..1
    float gap = 0.0f;         // metres between the two as it began; under zero is into it
    float size = 0.0f;        // metres: how tall a character is, how wide a thing is
    Kind kind = Kind::Foot;
    State state = State::Touched;
    Origin origin = Origin::Detected;
    With with = With::Ground;
    Reason reason = Reason::None;

    [[nodiscard]] bool open() const { return end >= kOpen; }
    [[nodiscard]] bool operator==(const Record&) const = default;
};

// Where a sole lay flat on the ground (ADR-3252). A foot's record begins as it first touches, which may be with its heel alone, or in
// a pose that is half another clip's. This is where all of it was down; a foot that never was has none.
struct Print {
    double at = 0.0;
    std::uint32_t record = 0; // the contact it is of
    glm::vec3 point{0.0f};    // world, on the ground under its middle
    glm::vec3 normal{0.0f, 1.0f, 0.0f};
    glm::vec3 direction{0.0f, 0.0f, 1.0f}; // from heel to toe, level
    glm::vec2 size{0.0f};     // metres: its length and width; zero when the model has no mesh to tell by
    [[nodiscard]] bool operator==(const Print&) const = default;
};

// Where a foot was drawn while a contact lasted, for the feet the pose puts on the ground after the clip has placed
// them. Worked out only when asked for (it means posing the character at every step), beside the log and not in it.
struct DrawnFoot {
    bool measured = false;
    float gap = 0.0f;       // metres from the ground at its nearest
    bool fullReach = false; // the leg was straight and the ground still further, at that moment
};

// Where a body was, every quarter of a metre: what bends grass and leaves a trail between footfalls.
struct PathSample {
    double at = 0.0;
    NameId entity = kNoName;
    glm::vec3 position{0.0f};
    glm::vec3 direction{0.0f, 0.0f, 1.0f};
    float radius = 0.0f;
    float height = 0.0f;
    float above = 0.0f; // metres from the ground to its lowest point; far when nothing is under it
    glm::vec3 normal{0.0f, 1.0f, 0.0f}; // of the ground under it
    NameId surface = kNoName;           // and what that is made of; none on water, or with nothing under it
    NameId on = kNoName;                // and what that is
    bool went = false;  // it came here over the ground, along `direction`: not where it began, and not straight down
    [[nodiscard]] bool operator==(const PathSample&) const = default;
};

// A planned hand on a plant pushes it (ADR-3261): how far over it had it at one step. The newest of a contact says how the
// plant goes on from there.
struct Push {
    double at = 0.0;
    std::uint32_t record = 0; // the contact it is of
    glm::vec2 place{0.0f};    // world xz: the plant's root, or by the hand on one wide enough to be parted
    glm::vec2 over{0.0f};     // the way it leans, 0..1 long
    float radius = 0.5f;      // metres
    [[nodiscard]] bool operator==(const Push&) const = default;
};

// A body as it is this instant.
struct Present {
    glm::vec3 base{0.0f}; // under its middle, at its lowest
    glm::vec3 direction{0.0f, 0.0f, 1.0f};
    float radius = 0.0f;
    float above = 0.0f; // metres from the ground to its lowest point
    float along = 0.0f; // 0..1: how much of what it presses goes along `direction`; the rest is outwards
};

using core::ChunkedList;

class ContactLog {
public:
    ContactLog();

    void clear();
    // Interned; the same names in the same order give the same ids, so two logs of one piece compare equal.
    [[nodiscard]] NameId intern(std::string_view name);
    [[nodiscard]] NameId findName(std::string_view name) const; // kNoName when never seen
    [[nodiscard]] const std::string& name(NameId id) const { return names_[id]; }

    // Fills in the ordinal and returns the record's index.
    std::uint32_t begin(Record record);
    void end(std::uint32_t index, double at);
    void path(const PathSample& sample) { path_.push(sample); }
    void print(const Print& print) { prints_.push(print); }
    void push(const Push& push) { pushes_.push(push); }
    // Forgets the records `keep` is false for, and says where each went: its new index, or kForgotten. A print and a push go
    // with the contact they are of. Names, ordinals and paths stay.
    static constexpr std::uint32_t kForgotten = 0xFFFFFFFFu;
    std::vector<std::uint32_t> keepOnly(const std::function<bool(const Record&)>& keep);

    [[nodiscard]] const ChunkedList<Record>& records() const { return records_; }
    [[nodiscard]] const ChunkedList<PathSample>& path() const { return path_; }
    [[nodiscard]] const ChunkedList<Print>& prints() const { return prints_; }
    [[nodiscard]] const ChunkedList<Push>& pushes() const { return pushes_; }
    [[nodiscard]] std::string idOf(const Record& record) const; // "visitor/left_foot/21"

    [[nodiscard]] bool operator==(const ContactLog& o) const {
        return names_ == o.names_ && records_ == o.records_ && path_ == o.path_ && prints_ == o.prints_ && pushes_ == o.pushes_;
    }
    [[nodiscard]] std::size_t snapshotBytes() const {
        return records_.snapshotBytes() + path_.snapshotBytes() + prints_.snapshotBytes() + pushes_.snapshotBytes() + ordinals_.size() * sizeof(Ordinal);
    }

private:
    struct Ordinal {
        NameId entity = kNoName;
        NameId part = kNoName;
        std::uint32_t last = 0;
        [[nodiscard]] bool operator==(const Ordinal&) const = default;
    };
    std::vector<std::string> names_;
    std::vector<Ordinal> ordinals_; // a handful for each body
    ChunkedList<Record> records_;
    ChunkedList<PathSample> path_;
    ChunkedList<Print> prints_;
    ChunkedList<Push> pushes_;
};

} // namespace avgen::contact
