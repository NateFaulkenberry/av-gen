#pragma once

// What answers a contact (ADR-3238): the scene's `"contacts"` block. A rule says "when this touches that, do these"; a
// response reads the contact log and never the detector that wrote it. What is answered at a second is worked out from
// the log and the second alone, so a play, a scrub and a range render answer alike.
//
// Every kind of response is one row of `responseKinds()`: its fields, their limits and what they mean. The file format,
// the schema an agent reads, shot overrides and the refusals are all made from that row.

#include "contact/contact_log.hpp"
#include "core/error.hpp"
#include "crowd/crowd_world.hpp"

#include <glm/glm.hpp>
#include <nlohmann/json.hpp>

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace avgen::contact {

enum class Do : std::uint8_t { Glow, Burst, Ripple, Signal, Pulse, Sound, Mark };
inline constexpr std::size_t kDoCount = 7;
enum class MarkShape : std::uint8_t { Foot, Hoof, Round, Trail, Worn }; // as the choices of a mark's `shape`; Worn is what a crowd makes of any

enum class FieldKind : std::uint8_t { Number, Color, Choice, Text };
struct FieldDesc {
    const char* name;
    FieldKind kind;
    glm::vec3 fallback; // a number in x; a choice's index in x
    float least, most;
    std::vector<const char*> choices;
    const char* docs;
};
struct ResponseDesc {
    const char* name = "";
    const char* docs = "";
    std::vector<FieldDesc> fields;
    std::uint32_t featured = 0; // how many may be going at once, by default; 0: no limit is needed
    std::uint32_t crowd = 0;
};
[[nodiscard]] const std::array<ResponseDesc, kDoCount>& responseKinds();
[[nodiscard]] const ResponseDesc& responseDesc(Do kind);
[[nodiscard]] bool doFromName(std::string_view name, Do& out);

struct Response {
    Do kind = Do::Glow;
    std::vector<glm::vec3> values; // as the fields of its kind; a number in x
    std::string text;              // of the field that is text, when there is one
    [[nodiscard]] float number(std::string_view field) const;
    [[nodiscard]] glm::vec3 color(std::string_view field) const;
    [[nodiscard]] double seconds() const; // from its start until nothing is left of it
    [[nodiscard]] bool operator==(const Response&) const = default;
};
[[nodiscard]] Response makeResponse(Do kind);

// Names: any one of them, and `*` at the end for "whatever begins so". Empty is anything.
using Names = std::vector<std::string>;
[[nodiscard]] bool anyOf(const Names& names, std::string_view name);

struct When {
    std::vector<Kind> kinds; // empty: any
    std::vector<With> with;
    Names surface, entity, other;
    float minIntensity = 0.0f;
    [[nodiscard]] bool operator==(const When&) const = default;
};
struct Rule {
    std::string name;
    When when;
    std::vector<Response> does;
    bool enabled = true;
    [[nodiscard]] bool operator==(const Rule&) const = default;
};
// A surface the scene names for itself: the first whose match fits.
struct SurfaceRule {
    std::string name;
    Names material, node, tag; // a word of the material's or the node's name, or a tag of the node
    [[nodiscard]] bool operator==(const SurfaceRule&) const = default;
};
struct Override {
    std::string rule;
    std::string shot; // or, without one, from..to
    double from = 0.0, to = 0.0;
    std::string entity;       // only for this one, when given
    std::int8_t enabled = -1; // -1: as the rule has it
    std::vector<std::pair<std::string, nlohmann::json>> set; // "glow.radius" -> 2.0
    [[nodiscard]] bool operator==(const Override&) const = default;
};
struct Budget {
    std::uint32_t featured = 0;
    std::uint32_t crowd = 0;
    [[nodiscard]] bool operator==(const Budget&) const = default;
};
struct ShotSpan {
    std::string name;
    double from = 0.0, to = 0.0;
    [[nodiscard]] bool operator==(const ShotSpan&) const = default;
};

// The piece's contact sounds as a whole (ADR-3241).
struct SoundSwitch {
    bool on = true;
    float level = 0.0f; // dB, down from where each sound lies under the music
    [[nodiscard]] bool operator==(const SoundSwitch&) const = default;
};
inline constexpr float kSoundLevelLeast = -30.0f;

struct RuleSet {
    SoundSwitch sound;
    std::vector<SurfaceRule> surfaces;
    std::vector<Rule> rules;
    std::vector<Override> overrides;
    Names crowd; // named ones that count as part of a crowd; a crowd's own people always do
    std::array<Budget, kDoCount> budgets;
    RuleSet();
    [[nodiscard]] bool empty() const { return *this == RuleSet{}; }
    [[nodiscard]] const Rule* find(std::string_view name) const;
    [[nodiscard]] bool operator==(const RuleSet&) const = default;
};
// Whether any rule could be heard, the switch aside.
[[nodiscard]] bool playsSounds(const RuleSet& rules);
[[nodiscard]] Result<RuleSet> rulesFromJson(const nlohmann::json& j);
[[nodiscard]] nlohmann::json rulesToJson(const RuleSet& rules);
// One response as it is written in a rule: {"glow": {"radius": 0.6}}.
[[nodiscard]] Result<Response> responseFromJson(const nlohmann::json& j, const std::string& rule);

// The scene's own name for a surface, or empty.
[[nodiscard]] std::string_view namedSurface(const RuleSet& rules, std::string_view material, std::string_view node,
                                            std::span<const std::string> tags);

// One contact, whoever noted it: a record of the log, or a crowd's footfall.
struct Cause {
    double at = 0.0;
    float intensity = 0.0f;
    Kind kind = Kind::Foot;
    With with = With::Ground;
    bool crowd = false;      // for the budget
    bool path = false;       // where a body went, not something it touched: a trail follows it, and nothing else answers
    float size = 0.0f;       // metres: how tall a character is, how wide a thing is
    glm::vec2 sole{0.0f};    // metres: a foot's length and width; zero when unknown
    std::uint32_t index = 0; // into what noted it
    glm::vec3 point{0.0f}, normal{0.0f, 1.0f, 0.0f}, direction{0.0f, 0.0f, 1.0f};
    std::string_view entity, other, surface;
    std::uint32_t drift = 0; // as `Floating::drift`: `point` is then where it is while that rests
};
[[nodiscard]] Cause causeOf(const ContactLog& log, std::uint32_t record, const RuleSet& rules);
// Of the print a foot left: where and when all of it was down, rather than where it first touched.
[[nodiscard]] Cause causeOf(const ContactLog& log, const Print& print, const RuleSet& rules);
[[nodiscard]] Cause causeOf(const crowd::Footfall& foot, std::string_view group, std::string_view surface);
// Of a place on a body's way, `sample` into the log's path. False when it left nothing there: it was over water or in the air.
[[nodiscard]] bool causeOf(const ContactLog& log, std::uint32_t sample, const RuleSet& rules, Cause& out);
// A pulse's parameter, with {entity} and {other} as they are for this contact.
[[nodiscard]] std::string pulsePath(const std::string& path, const Cause& cause);

enum class Held : std::uint8_t {
    No,
    Budget,   // newer ones took its place: `until` says when
    TooLight, // under the rule's minIntensity
    Again,    // a sound: the same thing is still making it
    Already,  // a sound: it was touching when the piece began
    Off,      // the rule, or a shot's override of it, is off
};
[[nodiscard]] const char* heldName(Held held);

struct Answer {
    Cause cause;
    std::uint32_t rule = 0;
    std::uint32_t response = 0; // into the rule's `does`
    Response what;              // with the shot's overrides
    double until = 0.0;
    float weight = 1.0f; // under 1 as its place is about to be taken, so that it does not vanish at once
    Held held = Held::No;
};

// The rules with their shots found: what is asked at every frame.
class Responder {
public:
    void set(RuleSet rules, std::span<const ShotSpan> shots);
    [[nodiscard]] const RuleSet& rules() const { return rules_; }
    [[nodiscard]] bool idle() const { return !any_; } // nothing can answer
    [[nodiscard]] double longest() const { return longest_; } // seconds the longest response lasts, marks aside
    [[nodiscard]] bool wants(Do kind) const { return wants_[static_cast<std::size_t>(kind)]; }

    // What one cause asks for, with the shot's overrides and with no thought of how many others there are.
    void asked(const Cause& cause, std::vector<Answer>& out) const { ask(cause, false, out); }
    // What is to be seen at `now`, but for marks (contact/marks.hpp): newest cause first, held ones left out. `causes` are in any order. Sounds are not among
    // them: they are laid out over the whole piece at once, from `all`.
    void at(std::span<const Cause> causes, double now, std::vector<Answer>& out) const;
    // Everything asked for by `causes`, in order, with what was held back and why.
    void all(std::span<const Cause> causes, std::vector<Answer>& out) const;

private:
    struct Span {
        std::uint32_t change = 0; // into the overrides
        double from = 0.0, to = 0.0;
    };
    [[nodiscard]] static bool matches(const Rule& rule, const Cause& cause);
    // Whether the rule is on for this cause; `what` is its responses with whatever the shot changes.
    [[nodiscard]] bool settle(std::uint32_t rule, const Cause& cause, std::vector<Response>& what) const;
    void ask(const Cause& cause, bool held, std::vector<Answer>& out) const;

    RuleSet rules_;
    std::vector<std::vector<Span>> spans_; // by rule
    std::array<bool, kDoCount> wants_{};
    double longest_ = 0.0;
    bool any_ = false;
};

// How long a response that lasts `seconds` takes to come up: a fifth of a second, or half of a shorter one.
[[nodiscard]] double riseOf(double seconds);
// A response's strength `age` seconds in, for one that lasts `seconds`: up within its rise, then gone smoothly.
[[nodiscard]] float envelope(double age, double seconds);

} // namespace avgen::contact
