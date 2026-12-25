#include "stage/staging.hpp"

#include "core/log.hpp"
#include "entity/entity.hpp"
#include "entity/navigation.hpp"
#include "params/run_writes.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace avgen::stage {

namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kDegrees = 180.0f / kPi;
// The candidate index's cell size. Large enough that a typical search radius touches a handful of
// cells and small enough that a cell is not the whole meadow; the grid costs one pass to build and
// the number is not load-bearing beyond that.
constexpr float kCellSize = 24.0f;
// How far a finished `MoveTo` may be from the point it resolved before it is a failure rather than
// an arrival (ADR-385). A centimetre: the tween's last frame lands on the goal exactly, so anything
// this check ever sees is a constraint silently overruling the author, which is the defect it
// exists to make loud. It is not a tolerance anybody should tune to make a shot pass.
constexpr float kArrivalTolerance = 0.01f;

[[nodiscard]] float smoothstep(float u) {
    const float t = std::clamp(u, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

[[nodiscard]] float wrapAngle(float a) {
    while (a > kPi) a -= 2.0f * kPi;
    while (a < -kPi) a += 2.0f * kPi;
    return a;
}

[[nodiscard]] float angleDelta(float from, float to) { return wrapAngle(to - from); }

[[nodiscard]] glm::vec2 flat(const glm::vec3& p) { return {p.x, p.z}; }

// FNV-1a, the same one `entity.cpp` uses to derive a seed from a name. A scenario with no seed of
// its own gets one from its name rather than from zero, so two scenarios in the same scene do not
// share a stream and a scene that renames one gets a different -- but still reproducible -- draw.
[[nodiscard]] std::uint32_t nameSeed(std::string_view name) {
    std::uint32_t h = 2166136261u;
    for (const char c : name) {
        h ^= static_cast<std::uint8_t>(c);
        h *= 16777619u;
    }
    return h == 0u ? 1u : h;
}

// Did the entity's Director tier fail in the update that just ran? `EntityWorld::actionEvents()`
// holds the last entity update's events, and the director runs *before* the next one, so this is
// the previous frame's verdict -- which is exactly the frame the queue drained on.
//
// Without it a `move` that came back `Unreachable` would drain the queue and read as arrival, and
// "the path was unavailable" would be indistinguishable from "it got there". That is the silent
// no-op this project keeps writing ADRs about, and it is the one failure a director most needs to
// hear: a saucer told to walk into a lake should give up and pick something else.
[[nodiscard]] bool actionFailed(const entity::EntityWorld& world, std::string_view entity,
                                std::string& reason) {
    for (const entity::ActionEvent& e : world.actionEvents()) {
        if (e.entity == entity && e.result == entity::ActionResult::Failed) {
            reason = e.reason.empty() ? std::string("failed") : e.reason;
            return true;
        }
    }
    return false;
}

} // namespace

// ---- names --------------------------------------------------------------------------------------

Value literal(float v) { return Value{.literal = v}; }
Value bound(std::string param, float fallback) {
    return Value{.literal = fallback, .param = std::move(param)};
}

const char* pickName(Pick pick) {
    switch (pick) {
    case Pick::Nearest: return "nearest";
    case Pick::Farthest: return "farthest";
    case Pick::Random: return "random";
    case Pick::First: return "first";
    }
    return "?";
}
std::optional<Pick> pickFromName(std::string_view name) {
    if (name == "nearest") return Pick::Nearest;
    if (name == "farthest") return Pick::Farthest;
    if (name == "random") return Pick::Random;
    if (name == "first") return Pick::First;
    return std::nullopt;
}

const char* stepKindName(StepKind kind) {
    switch (kind) {
    case StepKind::Wait: return "wait";
    case StepKind::MoveTo: return "moveTo";
    case StepKind::Follow: return "follow";
    case StepKind::LookAt: return "lookAt";
    case StepKind::Play: return "play";
    case StepKind::Show: return "show";
    case StepKind::Hide: return "hide";
    case StepKind::Set: return "set";
    case StepKind::Actions: return "actions";
    case StepKind::Attach: return "attach";
    case StepKind::Detach: return "detach";
    case StepKind::Release: return "release";
    case StepKind::Retire: return "retire";
    case StepKind::Return: return "return";
    }
    return "?";
}
std::optional<StepKind> stepKindFromName(std::string_view name) {
    if (name == "wait") return StepKind::Wait;
    if (name == "moveTo" || name == "moveBy" || name == "flyTo") return StepKind::MoveTo;
    if (name == "follow" || name == "hover") return StepKind::Follow;
    if (name == "lookAt" || name == "rotateTo" || name == "face") return StepKind::LookAt;
    if (name == "play" || name == "playAnimation" || name == "setAnimationState") return StepKind::Play;
    if (name == "show") return StepKind::Show;
    if (name == "hide") return StepKind::Hide;
    if (name == "set" || name == "fade") return StepKind::Set;
    if (name == "actions") return StepKind::Actions;
    if (name == "attach") return StepKind::Attach;
    if (name == "detach") return StepKind::Detach;
    if (name == "release") return StepKind::Release;
    if (name == "retire") return StepKind::Retire;
    if (name == "return") return StepKind::Return;
    return std::nullopt;
}

const char* travelName(Travel travel) {
    switch (travel) {
    case Travel::Fly: return "fly";
    case Travel::Walk: return "walk";
    }
    return "?";
}
std::optional<Travel> travelFromName(std::string_view name) {
    if (name == "fly") return Travel::Fly;
    if (name == "walk") return Travel::Walk;
    return std::nullopt;
}

const char* anchorName(Anchor anchor) {
    switch (anchor) {
    case Anchor::Travel: return "travel";
    case Anchor::Visual: return "visual";
    case Anchor::Drawn: return "drawn";
    }
    return "?";
}
std::optional<Anchor> anchorFromName(std::string_view name) {
    if (name == "travel" || name == "simulated") return Anchor::Travel;
    if (name == "visual") return Anchor::Visual;
    // "drawn" and "rendered" used to be spellings of `Visual`, which was the closest thing there
    // was to the flattened scene's answer. Now that there is a real one they name it instead. No
    // shipped scene used either word, so this renames nothing that existed.
    if (name == "drawn" || name == "rendered") return Anchor::Drawn;
    return std::nullopt;
}

const char* stageEventKindName(StageEventKind kind) {
    switch (kind) {
    case StageEventKind::Started: return "started";
    case StageEventKind::Bound: return "bound";
    case StageEventKind::Unbound: return "unbound";
    case StageEventKind::Beat: return "beat";
    case StageEventKind::Waiting: return "waiting";
    case StageEventKind::StepDone: return "stepDone";
    case StageEventKind::StepFailed: return "stepFailed";
    case StageEventKind::Retired: return "retired";
    case StageEventKind::Cycled: return "cycled";
    case StageEventKind::Finished: return "finished";
    case StageEventKind::Cancelled: return "cancelled";
    }
    return "?";
}

// ---- construction -------------------------------------------------------------------------------

Staging::Staging() = default;
Staging::~Staging() = default;

Staging::Checkpoint Staging::checkpoint(const params::ParameterSet& params) const {
    Checkpoint out;
    out.copy = std::shared_ptr<const Staging>(new Staging(*this));
    out.bases.reserve(written_.size());
    for (const Written& w : written_) {
        std::vector<float> now;
        if (const params::IParameter* p = params.find(w.path); p != nullptr) {
            for (std::size_t c = 0; c < p->componentCount(); ++c) {
                now.push_back(p->baseComponent(c));
            }
        }
        out.bases.push_back(std::move(now));
    }
    return out;
}

void Staging::restore(const Checkpoint& checkpoint, params::ParameterSet& params) {
    if (checkpoint.copy == nullptr) {
        return;
    }
    // What this director wrote goes back to the authored value first, as `reset` does, so a path the
    // checkpoint's director had not yet touched is left as the scene describes it.
    for (const Written& w : written_) {
        if (params::IParameter* p = params.find(w.path); p != nullptr) {
            params::setBaseOf(*p, params::authoredOf(*p, w.base, w.last));
        }
    }
    *this = *checkpoint.copy;
    for (std::size_t i = 0; i < written_.size() && i < checkpoint.bases.size(); ++i) {
        if (params::IParameter* p = params.find(written_[i].path); p != nullptr) {
            const std::vector<float>& b = checkpoint.bases[i];
            for (std::size_t c = 0; c < b.size() && c < p->componentCount(); ++c) {
                p->setBaseComponent(c, b[c]);
            }
        }
    }
}

namespace {

// Resolves one `Value` against a scenario's parameter list. A name that is not there is an error
// rather than a zero, because a parameter that silently reads zero is a scenario whose hover
// duration is nothing and whose search radius is nothing -- which looks exactly like a director
// that is broken for a reason nobody can find.
[[nodiscard]] Result<void> resolveValue(Value& v, const ScenarioDesc& scenario, const char* where) {
    if (!v.bound()) {
        v.index = -1;
        return {};
    }
    for (std::size_t i = 0; i < scenario.params.size(); ++i) {
        if (scenario.params[i].name == v.param) {
            v.index = static_cast<int>(i);
            return {};
        }
    }
    return fail("scenario '{}': {} names the parameter '{}', which the scenario does not declare",
                scenario.name, where, v.param);
}

// Two cues in one beat, each taking its *height* from the other, is a runaway.
//
// It is not a hypothetical. The shipped abduction had the saucer hovering `hoverHeight` above the
// cow while the cow rose to `liftHeight` under the saucer, and each frame both read the other's new
// y: measured, the pair climbed to 488 metres in four and a half seconds. It had been invisible
// because `ground` was pinning the cow to the terrain and breaking the loop -- so fixing grounding
// (ADR-210) is what *exposed* it, which is the usual shape of these.
//
// The horizontal half of that coupling is fine and is the point: a craft should follow a target
// that walks. Only the vertical half is circular, and only when neither end is anchored to
// something that does not move -- which is what `aboveGround` is: a height measured from the
// terrain rather than from the other body.
[[nodiscard]] bool verticalCycle(const BeatDesc& beat, std::string& a, std::string& b) {
    struct Link {
        std::string from;
        std::string to;
    };
    std::vector<Link> links;
    for (const CueDesc& cue : beat.cues) {
        for (const StepDesc& step : cue.steps) {
            if (step.kind != StepKind::MoveTo && step.kind != StepKind::Follow) {
                continue;
            }
            // Anchored to the ground, asking for no height at all, or resolved once and held:
            // not a live vertical reference.
            if (step.aboveGround || step.toRole.empty() || step.hold) {
                continue;
            }
            if (!step.height.bound() && step.height.literal == 0.0f && step.point.y == 0.0f) {
                continue;
            }
            const std::string& self = step.role.empty() ? cue.role : step.role;
            links.push_back(Link{.from = self, .to = step.toRole});
        }
    }
    for (const Link& x : links) {
        for (const Link& y : links) {
            if (x.from == y.to && x.to == y.from && x.from != x.to) {
                a = x.from;
                b = x.to;
                return true;
            }
        }
    }
    return false;
}

// The same shape of runaway, horizontally, and it only exists once a step can measure from where a
// body is *drawn* rather than from where the simulation put it.
//
// Two cues taking their horizontal station from each other is the thing ADR-210 called fine and is
// fine, because what goes round the loop each frame is the pair's own wobble -- a sinusoid whose
// time integral is bounded by amplitude/(2*pi*rate), and the shipped craft's is 0.3 m at 0.45 Hz,
// or eleven centimetres. `Anchor::Visual` puts the *behaviours'* offsets into the loop instead, and
// Glowmere's saucer drifts 2.4 m at 0.031 Hz -- an integral of about twelve metres. The same
// structure, three orders of magnitude apart, so the loop stops being benign exactly when a step
// asks for the drawn position.
//
// `hold` is the anchor here, the way `aboveGround` is the anchor for the vertical one: a station
// resolved once has nothing going round it.
[[nodiscard]] bool visualCycle(const BeatDesc& beat, std::string& a, std::string& b) {
    struct Link {
        std::string from;
        std::string to;
        bool visual = false;
    };
    // A part is its body. `actor.beam` is a particle node parented to `actor`, so a step that takes
    // its station from the beam is taking it from the saucer -- and a loop check that compared the
    // spelled role would have let exactly that pair through, which is the pair this work created.
    const auto body = [](const std::string& role) {
        const std::size_t dot = role.find('.');
        return dot == std::string::npos ? role : role.substr(0, dot);
    };
    std::vector<Link> links;
    for (const CueDesc& cue : beat.cues) {
        for (const StepDesc& step : cue.steps) {
            if (step.kind != StepKind::MoveTo && step.kind != StepKind::Follow) {
                continue;
            }
            if (step.toRole.empty() || step.hold) {
                continue;
            }
            const std::string& self = step.role.empty() ? cue.role : step.role;
            links.push_back(Link{.from = body(self),
                                 .to = body(step.toRole),
                                 .visual = step.anchor != Anchor::Travel});
        }
    }
    for (const Link& x : links) {
        for (const Link& y : links) {
            if (x.from == y.to && x.to == y.from && x.from != x.to && (x.visual || y.visual)) {
                a = x.from;
                b = x.to;
                return true;
            }
        }
    }
    return false;
}

[[nodiscard]] bool hasBeat(const ScenarioDesc& scenario, const std::string& name) {
    if (name.empty()) {
        return true;
    }
    return std::any_of(scenario.beats.begin(), scenario.beats.end(),
                       [&](const BeatDesc& b) { return b.name == name; });
}

} // namespace

Result<void> Staging::setDesc(StagingDesc desc) {
    ++epoch_; // ADR-700
    // Validate and resolve before anything is installed, so a description that would have run
    // half-way is refused whole.
    for (const ActorDesc& actor : desc.actors) {
        if (actor.name.empty()) {
            return fail("an actor has no name");
        }
    }
    for (ScenarioDesc& scenario : desc.scenarios) {
        if (scenario.name.empty()) {
            return fail("a scenario has no name");
        }
        if (scenario.beats.empty()) {
            return fail("scenario '{}' has no beats", scenario.name);
        }
        if (!scenario.actor.empty()) {
            const bool known = std::any_of(desc.actors.begin(), desc.actors.end(),
                                           [&](const ActorDesc& a) { return a.name == scenario.actor; });
            if (!known) {
                return fail("scenario '{}' names the actor '{}', which is not declared",
                            scenario.name, scenario.actor);
            }
        }
        for (const ScenarioParam& p : scenario.params) {
            if (p.name.empty()) {
                return fail("scenario '{}' declares a parameter with no name", scenario.name);
            }
        }
        for (BeatDesc& beat : scenario.beats) {
            if (!hasBeat(scenario, beat.then)) {
                return fail("scenario '{}', beat '{}': `then` names '{}', which is not a beat",
                            scenario.name, beat.name, beat.then);
            }
            if (!hasBeat(scenario, beat.otherwise)) {
                return fail("scenario '{}', beat '{}': `otherwise` names '{}', which is not a beat",
                            scenario.name, beat.name, beat.otherwise);
            }
            if (auto r = resolveValue(beat.stillSpeed, scenario, "a beat's stillSpeed"); !r) {
                return r;
            }
            if (auto r = resolveValue(beat.startAt, scenario, "a beat's startAt"); !r) {
                return r;
            }
            for (QueryDesc& q : beat.find) {
                if (!q.valid()) {
                    return fail("scenario '{}', beat '{}': a find binds no role", scenario.name,
                                beat.name);
                }
                if (auto r = resolveValue(q.radius, scenario, "a find's radius"); !r) return r;
                if (auto r = resolveValue(q.minRadius, scenario, "a find's minRadius"); !r) return r;
                if (auto r = resolveValue(q.clearance, scenario, "a find's clearance"); !r) return r;
            }
            std::string a;
            std::string b;
            if (verticalCycle(beat, a, b)) {
                return fail("scenario '{}', beat '{}': '{}' takes its height from '{}' and '{}' "
                            "takes its height from '{}' -- each frame both read the other's new "
                            "height and the pair climbs away. Anchor one of them with "
                            "`aboveGround`.",
                            scenario.name, beat.name, a, b, b, a);
            }
            if (visualCycle(beat, a, b)) {
                return fail("scenario '{}', beat '{}': '{}' and '{}' each take their station from "
                            "the other and one of them measures from the drawn position, so the "
                            "behaviours' own offsets go round the loop every frame and the pair "
                            "walks away. Hold one of the two stations with `hold`.",
                            scenario.name, beat.name, a, b);
            }
            for (CueDesc& cue : beat.cues) {
                for (StepDesc& step : cue.steps) {
                    const char* w = stepKindName(step.kind);
                    if (auto r = resolveValue(step.duration, scenario, w); !r) return r;
                    if (auto r = resolveValue(step.height, scenario, w); !r) return r;
                    if (auto r = resolveValue(step.speed, scenario, w); !r) return r;
                    if (auto r = resolveValue(step.tolerance, scenario, w); !r) return r;
                    if (auto r = resolveValue(step.clearance, scenario, w); !r) return r;
                    if (auto r = resolveValue(step.spin, scenario, w); !r) return r;
                    if (auto r = resolveValue(step.wobble, scenario, w); !r) return r;
                    if (auto r = resolveValue(step.wobbleRate, scenario, w); !r) return r;
                    if (auto r = resolveValue(step.to, scenario, w); !r) return r;
                    if (auto r = resolveValue(step.from, scenario, w); !r) return r;
                    if (auto r = resolveValue(step.rate, scenario, w); !r) return r;
                }
            }
        }
    }

    desc_ = std::move(desc);
    runs_.clear();
    runs_.resize(desc_.scenarios.size());
    for (std::size_t i = 0; i < runs_.size(); ++i) {
        const ScenarioDesc& s = desc_.scenarios[i];
        runs_[i].scenario = i;
        const std::uint32_t seed =
            s.seed != 0 ? s.seed : nameSeed(s.name);
        runs_[i].rng = Rng(seed);
    }

    // The tags any query mentions. This is what keeps the candidate index off the "brute-force
    // search across every scene entity" the brief forbids: an index built from the entities a
    // query could possibly want is usually a dozen animals, not the world.
    searchTags_.clear();
    for (const ScenarioDesc& s : desc_.scenarios) {
        for (const BeatDesc& b : s.beats) {
            for (const QueryDesc& q : b.find) {
                if (!q.tag.empty() &&
                    std::find(searchTags_.begin(), searchTags_.end(), q.tag) == searchTags_.end()) {
                    searchTags_.push_back(q.tag);
                }
            }
        }
    }
    needSearch_ = true;
    lastSearch_ = -1.0e30;
    claims_.clear();
    retired_.clear();
    problems_.clear();
    report_ = StageReport{};
    return {};
}

void Staging::clear() {
    ++epoch_; // ADR-700
    desc_ = StagingDesc{};
    runs_.clear();
    claims_.clear();
    retired_.clear();
    candidates_.clear();
    candidatePoints_.clear();
    searchTags_.clear();
    written_.clear();
    events_.clear();
    lastBeats_.clear();
    log_.clear();
    problems_.clear();
    report_ = StageReport{};
    needSearch_ = true;
}

// ---- parameters ---------------------------------------------------------------------------------

void Staging::registerParameters(params::ParameterSet& params, const std::string& prefix) {
    ++epoch_; // ADR-700
    prefix_ = prefix;
    registered_.clear();
    for (std::size_t i = 0; i < desc_.scenarios.size(); ++i) {
        const ScenarioDesc& scenario = desc_.scenarios[i];
        Run& run = runs_[i];
        run.params.clear();
        for (const ScenarioParam& p : scenario.params) {
            const std::string path = prefix + scenario.name + "/" + p.name;
            const float lo = std::min(p.min, p.max);
            const float hi = std::max(p.min, p.max);
            run.params.push_back(&params.add(params::ParamDesc<float>{
                .path = path,
                .defaultValue = std::clamp(p.value, lo, hi),
                .hardMin = lo,
                .hardMax = hi,
                .label = p.label}));
            registered_.push_back(path);
        }
    }
}

void Staging::unregisterParameters(params::ParameterSet& params) {
    ++epoch_; // ADR-700
    for (const std::string& path : registered_) {
        params.remove(path);
    }
    registered_.clear();
    for (Run& run : runs_) {
        run.params.clear();
    }
}

float Staging::value(const Run& run, const Value& v) const {
    if (v.index >= 0 && static_cast<std::size_t>(v.index) < run.params.size() &&
        run.params[static_cast<std::size_t>(v.index)] != nullptr) {
        return run.params[static_cast<std::size_t>(v.index)]->value();
    }
    // Registration has not happened yet, or the scenario declared the parameter and nobody
    // registered it. The authored default is the honest answer, and it is the same number.
    if (v.index >= 0) {
        const ScenarioDesc& s = desc_.scenarios[run.scenario];
        const auto i = static_cast<std::size_t>(v.index);
        if (i < s.params.size()) {
            return s.params[i].value;
        }
    }
    return v.literal;
}

float Staging::parameter(std::string_view scenario, std::string_view name) const {
    for (const Run& run : runs_) {
        const ScenarioDesc& s = desc_.scenarios[run.scenario];
        if (s.name != scenario) {
            continue;
        }
        for (std::size_t i = 0; i < s.params.size(); ++i) {
            if (s.params[i].name == name) {
                return i < run.params.size() && run.params[i] != nullptr ? run.params[i]->value()
                                                                        : s.params[i].value;
            }
        }
    }
    return 0.0f;
}

bool Staging::setParameter(std::string_view scenario, std::string_view name, float v) {
    for (Run& run : runs_) {
        const ScenarioDesc& s = desc_.scenarios[run.scenario];
        if (s.name != scenario) {
            continue;
        }
        for (std::size_t i = 0; i < s.params.size(); ++i) {
            if (s.params[i].name == name && i < run.params.size() && run.params[i] != nullptr) {
                const float clamped = std::clamp(v, s.params[i].min, s.params[i].max);
                // Base *and* final. The base is what a save writes and what the next
                // `resetFinals` restores; the final is what everything reads this frame, and a
                // caller that set a knob and read back the value it replaced would be a caller
                // debugging the wrong thing.
                run.params[i]->setBase(clamped);
                run.params[i]->setFinalComponent(0, clamped);
                return true;
            }
        }
    }
    return false;
}

// ---- the sequencer's API ------------------------------------------------------------------------

bool Staging::start(std::string_view scenario, double now) {
    for (Run& run : runs_) {
        if (desc_.scenarios[run.scenario].name != scenario) {
            continue;
        }
        run.running = true;
        run.beat = 0;
        run.entered = false;
        run.cycle = 0;
        run.beatStart = now;
        run.bindings.clear();
        run.cues.clear();
        const ScenarioDesc& s = desc_.scenarios[run.scenario];
        const std::uint32_t seed =
            s.seed != 0 ? s.seed : nameSeed(s.name);
        run.rng = Rng(seed);
        events_.push_back(StageEvent{.kind = StageEventKind::Started, .scenario = s.name, .time = now});
        return true;
    }
    return false;
}

bool Staging::stop(std::string_view scenario, double now) {
    for (Run& run : runs_) {
        if (desc_.scenarios[run.scenario].name != scenario || !run.running) {
            continue;
        }
        StageContext ctx;
        ctx.time = now;
        // The world the last update ran against, so a cancellation actually lets the bodies go. A
        // `stop` that left a cow held twenty metres in the air by a shot that is over would be the
        // "permanently running/broken state" the brief asks the director not to end up in.
        ctx.world = lastWorld_;
        ctx.params = lastParams_;
        finish(run, ctx, StageEventKind::Cancelled);
        return true;
    }
    return false;
}

bool Staging::trigger(std::string_view scenario, std::string_view beatName, double now) {
    for (Run& run : runs_) {
        const ScenarioDesc& s = desc_.scenarios[run.scenario];
        if (s.name != scenario) {
            continue;
        }
        for (std::size_t i = 0; i < s.beats.size(); ++i) {
            if (s.beats[i].name != beatName) {
                continue;
            }
            run.running = true;
            run.beat = i;
            run.entered = false;
            run.beatStart = now;
            run.cues.clear();
            return true;
        }
        return false;
    }
    return false;
}

bool Staging::running(std::string_view scenario) const {
    for (const Run& run : runs_) {
        if (desc_.scenarios[run.scenario].name == scenario) {
            return run.running;
        }
    }
    return false;
}

int Staging::cycles(std::string_view scenario) const {
    for (const Run& run : runs_) {
        if (desc_.scenarios[run.scenario].name == scenario) {
            return run.cycle;
        }
    }
    return 0;
}

std::string_view Staging::beat(std::string_view scenario) const {
    for (const Run& run : runs_) {
        const ScenarioDesc& s = desc_.scenarios[run.scenario];
        if (s.name == scenario && run.running && run.beat < s.beats.size()) {
            return s.beats[run.beat].name;
        }
    }
    return {};
}

std::string_view Staging::binding(std::string_view scenario, std::string_view role) const {
    for (const Run& run : runs_) {
        if (desc_.scenarios[run.scenario].name != scenario) {
            continue;
        }
        for (const Binding& b : run.bindings) {
            if (b.role == role) {
                return b.entity;
            }
        }
    }
    return {};
}

// ---- roles --------------------------------------------------------------------------------------

std::string Staging::resolveName(const Run& run, std::string_view role) const {
    if (role.empty()) {
        return {};
    }
    // "<role>.<part>": the actor's named part. The whole of why a step can say `actor.beam` without
    // knowing the beam's entity is called `visitor-beam`.
    const std::size_t dot = role.find('.');
    const std::string_view head = dot == std::string_view::npos ? role : role.substr(0, dot);
    const std::string_view part = dot == std::string_view::npos ? std::string_view{} : role.substr(dot + 1);

    std::string actorName;
    std::string entityName;
    for (const Binding& b : run.bindings) {
        if (b.role == head) {
            actorName = b.actor;
            entityName = b.entity;
            break;
        }
    }
    if (entityName.empty() && actorName.empty()) {
        // Not a bound role: take it as a literal entity name, which is what a hand-written cue that
        // names a prop directly wants.
        entityName = std::string(head);
    }
    if (part.empty()) {
        return entityName;
    }
    if (actorName.empty()) {
        return {};
    }
    for (const ActorDesc& a : desc_.actors) {
        if (a.name != actorName) {
            continue;
        }
        for (const ActorPart& p : a.parts) {
            if (p.name == part) {
                return p.entity;
            }
        }
    }
    return {};
}

entity::Entity* Staging::resolve(const Run& run, std::string_view role,
                                 const StageContext& ctx) const {
    if (ctx.world == nullptr) {
        return nullptr;
    }
    const std::string name = resolveName(run, role);
    return name.empty() ? nullptr : ctx.world->find(name);
}

void Staging::bindRole(Run& run, const std::string& role, const std::string& entity,
                       const std::string& actor, const entity::Entity* body) {
    Binding* bound = nullptr;
    for (Binding& b : run.bindings) {
        if (b.role == role) {
            b.entity = entity;
            b.actor = actor;
            bound = &b;
            break;
        }
    }
    if (bound == nullptr) {
        run.bindings.push_back(Binding{.role = role, .actor = actor, .entity = entity});
        bound = &run.bindings.back();
    }
    // ADR-984: the body's place and facing as the run takes it, for a `Return` to put it back.
    bound->hasHome = body != nullptr;
    if (body != nullptr) {
        bound->home = body->state().position();
        bound->homeYaw = body->state().yaw;
    }
}

// ---- claims -------------------------------------------------------------------------------------

bool Staging::claimed(std::string_view entity) const {
    return std::any_of(claims_.begin(), claims_.end(),
                       [&](const Claim& c) { return c.entity == entity; });
}

// Is this body one the director owns -- an actor, or one of an actor's parts?
//
// Glowmere's tractor beam is authored *invisible* and shown for the four seconds it fires, so a rule
// about invisibility that does not except the director's own bodies retires the beam. That cost two
// tests: the saucer beamed at nothing, and a camera test lost the precondition it was built around.
bool Staging::isDirectorsOwn(std::string_view name) const {
    for (const ActorDesc& a : desc_.actors) {
        if (a.driven() == name) {
            return true;
        }
        for (const ActorPart& p : a.parts) {
            if (p.entity == name || p.name == name) {
                return true;
            }
        }
    }
    return false;
}

// Would anybody see this body if the camera looked at it?
//
// Reported as "once that animal has been abducted it becomes invisible; the UFO should never target
// invisible animals". Within one session `isRetired` already covered it. What it did not survive is
// a **reload**: `retired_` is runtime state and `visible` is saved, so reopening a project whose
// cows had all been abducted gave a fresh scenario an empty retired list and a farm of invisible
// animals it was perfectly willing to fly to, hover over and beam at nothing.
//
// The **base**, not the final, and that is the whole reason this is safe to ask per query. A `hide`
// step writes the base (`writeParameter` ends in `setBaseComponent`) and the base is what a project
// file carries, so this reads "somebody hid this and it stayed hidden". The final additionally
// carries whatever a modulation route is doing this instant, and filtering on that would make the
// director's choice of subject depend on the frame it happened to ask on.
bool Staging::hiddenForGood(const entity::Entity& e, const StageContext& ctx) const {
    if (ctx.params == nullptr || ctx.world == nullptr || isDirectorsOwn(e.name())) {
        return false;
    }
    std::vector<std::string> tried;
    const std::string path = ctx.world->resolveTarget(e, "visible", "entity/", &tried);
    if (path.empty()) {
        return false; // nothing can hide it, so it is not hidden
    }
    const params::IParameter* p = ctx.params->find(path);
    return p != nullptr && p->baseComponent(0) <= 0.5f;
}

bool Staging::isRetired(std::string_view entity) const {
    return std::find(retired_.begin(), retired_.end(), entity) != retired_.end();
}

void Staging::releaseClaims(const Run& run) {
    const std::string holder = desc_.scenarios[run.scenario].name + "/";
    claims_.erase(std::remove_if(claims_.begin(), claims_.end(),
                                 [&](const Claim& c) {
                                     return c.holder.compare(0, holder.size(), holder) == 0;
                                 }),
                  claims_.end());
}

// ---- the candidate index ------------------------------------------------------------------------

void Staging::refreshCandidates(const StageContext& ctx) {
    if (ctx.world == nullptr) {
        return;
    }
    const ScenarioDesc* soonest = nullptr;
    for (const Run& run : runs_) {
        if (run.running) {
            const ScenarioDesc& s = desc_.scenarios[run.scenario];
            if (soonest == nullptr || s.searchInterval < soonest->searchInterval) {
                soonest = &s;
            }
        }
    }
    const double interval = soonest != nullptr ? std::max(soonest->searchInterval, 0.0) : 0.5;
    if (!needSearch_ && ctx.time - lastSearch_ < interval) {
        return;
    }
    lastSearch_ = ctx.time;
    needSearch_ = false;

    candidates_.clear();
    candidatePoints_.clear();
    const auto& entities = ctx.world->entities();
    for (std::size_t i = 0; i < entities.size(); ++i) {
        const entity::Entity& e = *entities[i];
        // Only the entities a query could possibly want. An empty tag list means the description
        // asks no tag question at all, and then every entity is a candidate -- which is honest and
        // is also the case that never arises in a scene big enough for it to matter.
        bool wanted = searchTags_.empty();
        for (const std::string& tag : searchTags_) {
            const auto& tags = e.desc().tags;
            if (std::find(tags.begin(), tags.end(), tag) != tags.end() || e.desc().profile == tag) {
                wanted = true;
                break;
            }
        }
        if (!wanted) {
            continue;
        }
        candidates_.push_back(Candidate{.name = e.name(), .position = e.state().position(), .entity = i});
        candidatePoints_.push_back(e.state().position());
    }
    grid_.build(candidatePoints_, kCellSize);
    ++report_.searches;
    report_.candidates = candidates_.size();
}

// ---- queries ------------------------------------------------------------------------------------

bool Staging::runQuery(Run& run, const QueryDesc& query, const StageContext& ctx) {
    ++report_.queries;
    if (ctx.world == nullptr) {
        return false;
    }
    // FindEntity: an exact name, which does not want an index at all.
    if (!query.name.empty()) {
        const entity::Entity* e = ctx.world->find(query.name);
        if (e == nullptr || (query.excludeRetired && isRetired(query.name)) ||
            (query.excludeClaimed && claimed(query.name))) {
            ++report_.unbound;
            return false;
        }
        bindRole(run, query.bind, query.name, {}, e);
        if (query.claim) {
            claims_.push_back(
                Claim{.entity = query.name,
                      .holder = desc_.scenarios[run.scenario].name + "/" + query.bind});
        }
        ++report_.bound;
        return true;
    }

    glm::vec3 center = query.center;
    if (!query.from.empty()) {
        const entity::Entity* origin = resolve(run, query.from, ctx);
        if (origin == nullptr) {
            ++report_.unbound;
            return false;
        }
        center = origin->state().position();
    }
    const float radius = value(run, query.radius);
    const float minRadius = value(run, query.minRadius);
    const float clearance = value(run, query.clearance);
    const entity::Navigator& nav = ctx.world->navigator();

    // The disc query, over the cached index rather than over the scene. When the radius is 0 the
    // query is over the candidate set as a whole, which is still bounded by the tag filter.
    hits_.clear();
    if (radius > 0.0f) {
        grid_.query(center, radius, hits_);
    } else {
        hits_.resize(candidates_.size());
        for (std::uint32_t i = 0; i < hits_.size(); ++i) {
            hits_[i] = i;
        }
    }

    std::size_t best = candidates_.size();
    float bestScore = query.pick == Pick::Farthest ? -1.0f : std::numeric_limits<float>::max();
    std::size_t matches = 0;
    for (const std::uint32_t hit : hits_) {
        const Candidate& c = candidates_[hit];
        ++report_.tested;
        if (query.excludeRetired && isRetired(c.name)) {
            continue;
        }
        if (query.excludeClaimed && claimed(c.name)) {
            continue;
        }
        const entity::Entity* e = ctx.world->entities()[c.entity].get();
        if (e == nullptr || e->name() != c.name) {
            continue; // the entity set changed under the index; it rebuilds next interval
        }
        if (hiddenForGood(*e, ctx)) {
            continue; // nobody can see it; it is not a thing to make a shot about
        }
        if (!query.tag.empty()) {
            const auto& tags = e->desc().tags;
            if (std::find(tags.begin(), tags.end(), query.tag) == tags.end() &&
                e->desc().profile != query.tag) {
                continue;
            }
        }
        // Live position, not the indexed one: the index is a search structure, and an answer that
        // was true half a second ago is the wrong place to fly to.
        const glm::vec3 p = e->state().position();
        const float distance = glm::length(p - center);
        if (radius > 0.0f && distance > radius) {
            continue;
        }
        if (minRadius > 0.0f && distance < minRadius) {
            continue;
        }
        if (clearance > 0.0f && nav.valid() && nav.canopyHeight(flat(p)) > clearance) {
            continue; // under a tree: the beam would not reach and the shot would not read
        }
        if (query.requireNavigable && nav.valid() && !nav.navigable(flat(p))) {
            continue;
        }
        ++matches;
        float score = 0.0f;
        switch (query.pick) {
        case Pick::Nearest: score = distance; break;
        case Pick::Farthest: score = -distance; break;
        // A stable key rather than a draw per candidate, so the winner does not depend on how many
        // candidates happened to be examined before it.
        case Pick::Random:
            score = static_cast<float>((run.rng.nextU32() ^ nameSeed(c.name)) & 0xFFFFu);
            break;
        case Pick::First: score = static_cast<float>(hit); break;
        }
        if (score < bestScore) {
            bestScore = score;
            best = hit;
        }
    }
    (void)matches;
    if (best >= candidates_.size()) {
        ++report_.unbound;
        return false;
    }
    const std::string& won = candidates_[best].name;
    bindRole(run, query.bind, won, {}, ctx.world->entities()[candidates_[best].entity].get());
    if (query.claim) {
        claims_.push_back(Claim{.entity = won,
                                .holder = desc_.scenarios[run.scenario].name + "/" + query.bind});
    }
    ++report_.bound;
    return true;
}

// ---- points -------------------------------------------------------------------------------------

// The one place that turns "a body" and "which of its positions" into a world point.
//
// Spelled once, as a member, because there are now two callers that must not disagree: a step's
// *destination* (`resolvePoint`) and the point *of the moving body* that is put on it (`MoveTo`).
// They were one question asked from one side, and the day a lift had to land the animal's body --
// not its origin -- on the beam's axis -- not the craft's origin -- they became two.
//
// `Drawn` falls back to `Visual` rather than failing -- a scenario that stalled because frame zero
// had nothing flattened yet would be a worse answer than one that used the arithmetic for a frame --
// but it says so, once, and that half is not optional. A caller that drives the director without
// `Composition::update` never flattens anything, and the fallback for a *parented* node is a point
// in the wrong space: `test_abduction_poc`'s frame loop was exactly that caller, and the silent
// version of this flew a sheep 152 m across the valley without a word in the log.
glm::vec3 Staging::pointOn(const entity::Entity& e, Anchor anchor, const StageContext& ctx) const {
    if (anchor == Anchor::Drawn) {
        VisualPlacement vp;
        const std::string& node = e.desc().node.empty() ? e.desc().name : e.desc().node;
        if (ctx.visuals != nullptr && ctx.visuals->visualPlacement(node, vp)) {
            return vp.centre;
        }
        // Said out loud, once. `Drawn` is answerable only by something that has flattened the
        // scene, and a caller that drives the director without `Composition::update` has not --
        // which is a legitimate thing for a headless tool to be, and an illegitimate thing to be
        // silent about, because what it falls back to is a *different point* by metres.
        if (!warnedNoDrawn_) {
            warnedNoDrawn_ = true;
            log::warn("staging: a step asked for the drawn position of '{}' and nothing has "
                      "flattened the scene (no Composition::update this frame); falling back to "
                      "Entity::visualPosition(), which for a parented node is in the wrong space",
                      node);
        }
    }
    if (anchor == Anchor::Travel) {
        return e.state().position();
    }
    return e.visualPosition();
}

// How far the body's own drawn centre is from the node origin the director actually writes, in
// world metres. Subtracted from a destination so that what lands there is the body rather than the
// origin -- and zero, exactly, for anything that does not ask.
//
// It is *not* a magic offset: it is the asset's own model-space centre, read out of the flattened
// scene (so it carries the glTF node chain and the node's scale), already rotated into world by the
// body's own facing (so it is a different vector for every one of the four yaws in the lab, which
// is the point). Nothing here is tuned and nothing here is per-species.
glm::vec3 Staging::placementOffset(const entity::Entity& e, Anchor place,
                                   const StageContext& ctx) const {
    if (place != Anchor::Drawn || ctx.visuals == nullptr) {
        return glm::vec3(0.0f);
    }
    // No warning here and no fallback: a placement offset that cannot be computed is *zero*, which
    // is exactly what every step did before this field existed. `pointOn` has already said so.
    VisualPlacement vp;
    const std::string& node = e.desc().node.empty() ? e.desc().name : e.desc().node;
    if (!ctx.visuals->visualPlacement(node, vp)) {
        return glm::vec3(0.0f);
    }
    return vp.offset();
}

bool Staging::resolvePoint(const Run& run, std::string_view role, const StepDesc& step,
                           const StageContext& ctx, glm::vec3& out) const {
    const auto placeOf = [&](const entity::Entity& e) {
        return pointOn(e, step.anchor, ctx);
    };
    glm::vec3 base(0.0f);
    if (!step.toRole.empty()) {
        const entity::Entity* target = resolve(run, step.toRole, ctx);
        if (target == nullptr) {
            return false;
        }
        base = placeOf(*target);
    } else if (step.relative) {
        const entity::Entity* self = resolve(run, role, ctx);
        if (self == nullptr) {
            return false;
        }
        base = placeOf(*self);
    }
    out = base + step.point;
    const float height = value(run, step.height);
    if (step.aboveGround && ctx.world != nullptr && ctx.world->navigator().valid()) {
        out.y = ctx.world->navigator().groundHeight(flat(out)) + height;
    } else {
        out.y += height;
    }
    return true;
}

// ---- parameters a step writes ---------------------------------------------------------------------

// `role` is the *resolved* role -- the step's own, or the cue's when the step named none. Taking
// the step's raw field here was a bug that made every `show`, `hide` and `set` in a cue that relied
// on the cue's role fail silently, and the test that should have caught it passed for a different
// reason (a bool parameter whose fixture gave it a hard range of [false, false], so "hidden" was
// already what it held). ADR-182: a probe that cannot fail proves nothing.
std::string Staging::parameterPath(const Run& run, std::string_view role, std::string_view what,
                                   const StageContext& ctx) const {
    std::string target = what.empty() ? std::string("visible") : std::string(what);
    if (target.find('/') != std::string::npos) {
        return target; // an absolute path, written as the author wrote it
    }
    if (ctx.world == nullptr) {
        return {};
    }
    const entity::Entity* e = resolve(run, role, ctx);
    if (e == nullptr) {
        return {};
    }
    // The same resolution an entity reaction's target gets, so "spawnRate" on a particle node finds
    // `particles/<node>/spawnRate` and "visible" finds `nodes/<node>/visible` -- one rule, and the
    // director does not get its own spelling of it.
    std::vector<std::string> tried;
    std::string path = ctx.world->resolveTarget(*e, target, "entity/", &tried);
    return path;
}

void Staging::writeParameter(const Run& run, std::string_view role, const std::string& path,
                             float v, const StageContext& ctx, int component) {
    if (ctx.params == nullptr || path.empty()) {
        return;
    }
    params::IParameter* p = ctx.params->find(path);
    if (p == nullptr) {
        const std::string message = fmt::format("staging: no parameter '{}'", path);
        if (std::find(problems_.begin(), problems_.end(), message) == problems_.end()) {
            problems_.push_back(message);
            log::warn("{}", message);
        }
        return;
    }
    // Remember the authored value the first time this director touches a parameter, so `reset`
    // can put the scene back exactly as the file described it. Writing the *base* rather than the
    // final, because finals are rebuilt from bases every frame and a beam that had to be re-lit
    // sixty times a second would be a beam nothing else could modulate.
    auto written = std::find_if(written_.begin(), written_.end(), [&](const Written& w) { return w.path == path; });
    if (written == written_.end()) {
        Written w;
        w.path = path;
        for (std::size_t c = 0; c < p->componentCount(); ++c) {
            w.base.push_back(p->baseComponent(c));
        }
        // Who reached it, so the Inspector can say so (ADR-241). Recorded on the first write
        // alongside the authored base, because that is the moment the fact is known and the two
        // have exactly the same lifetime -- `reset` clears both.
        w.scenario = desc_.scenarios[run.scenario].name;
        w.role = std::string(role);
        w.entity = resolveName(run, role);
        w.last = w.base;
        written = written_.insert(written_.end(), std::move(w));
    } else {
        written->base = params::authoredOf(*p, written->base, written->last);
        written->last = params::baseOf(*p);
    }
    // ADR-928: one component, the one the step names. Out of range is refused rather than clamped
    // onto component 0 -- a colour step that wrote red when it asked for blue would be a beam that
    // is the wrong colour for a reason nobody could find.
    if (component < 0 || static_cast<std::size_t>(component) >= p->componentCount()) {
        const std::string message = fmt::format("staging: '{}' has no component {}", path, component);
        if (std::find(problems_.begin(), problems_.end(), message) == problems_.end()) {
            problems_.push_back(message);
            log::warn("{}", message);
        }
        return;
    }
    writeBase(*p, static_cast<std::size_t>(component), v);
    written->last[static_cast<std::size_t>(component)] = p->baseComponent(static_cast<std::size_t>(component));
}

void Staging::writeBase(params::IParameter& p, std::size_t component, float v) {
    const float before = p.baseComponent(component);
    p.setBaseComponent(component, v);
    if (p.baseComponent(component) != before &&
        std::none_of(late_.begin(), late_.end(), [&](const Late& l) { return l.component == component && l.path == p.path(); })) {
        late_.push_back({p.path(), component, before});
    }
}

void Staging::holdBack(params::ParameterSet& params) const {
    for (const Late& l : late_) {
        if (params::IParameter* p = params.find(l.path); p != nullptr && l.component < p->componentCount()) {
            p->setFinalComponent(l.component, p->finalComponent(l.component) + l.before - p->baseComponent(l.component));
        }
    }
}

// ---- "why is this parameter moving?" --------------------------------------------------------------

bool Staging::wrote(std::string_view path) const {
    return std::any_of(written_.begin(), written_.end(), [&](const Written& w) { return w.path == path; });
}

std::vector<std::pair<params::IParameter*, std::vector<float>>> Staging::authoredValues(
    params::ParameterSet& params) const {
    std::vector<std::pair<params::IParameter*, std::vector<float>>> out;
    for (const Written& w : written_) {
        params::IParameter* p = params.find(w.path);
        if (p == nullptr || p->componentCount() != w.last.size()) {
            continue;
        }
        std::vector<float> authored = params::authoredOf(*p, w.base, w.last);
        if (authored != params::baseOf(*p)) {
            out.emplace_back(p, std::move(authored));
        }
    }
    return out;
}

std::vector<Staging::PathWriter> Staging::writersOf(std::string_view path) const {
    std::vector<PathWriter> out;
    // One entry per scenario, because this answers "what can write this" and a scenario that both
    // declares an absolute target and has since written it is one answer, not two. Deliberately not
    // keyed on the role as well: a `set` step naming an absolute path still carries its cue's role,
    // so keying on the pair would report the same scenario twice.
    const auto already = [&out](std::string_view scenario) {
        return std::any_of(out.begin(), out.end(),
                           [&](const PathWriter& w) { return w.scenario == scenario; });
    };
    const auto isRunning = [this](std::string_view scenario) {
        return std::any_of(runs_.begin(), runs_.end(), [&](const Run& r) {
            return r.running && desc_.scenarios[r.scenario].name == scenario;
        });
    };

    // Observed. A role-relative target can only be known this way: the path it resolves to does not
    // exist until the role binds to a body.
    for (const Written& w : written_) {
        if (w.path != path) {
            continue;
        }
        PathWriter pw;
        pw.path = w.path;
        pw.scenario = w.scenario;
        pw.role = w.role;
        pw.running = isRunning(w.scenario);
        pw.live = true;
        out.push_back(std::move(pw));
    }

    // Declared. A step that names an absolute path is answerable from the description alone, which
    // is the whole point -- a beam nobody has fired yet still has a director that can hide it, and
    // "nothing modulates this" would be the wrong answer to give about it.
    for (const ScenarioDesc& sc : desc_.scenarios) {
        for (const BeatDesc& beat : sc.beats) {
            for (const CueDesc& cue : beat.cues) {
                for (const StepDesc& step : cue.steps) {
                    if (step.kind != StepKind::Show && step.kind != StepKind::Hide &&
                        step.kind != StepKind::Set) {
                        continue;
                    }
                    if (step.target.find('/') == std::string::npos || step.target != path) {
                        continue;
                    }
                    if (already(sc.name)) {
                        continue;
                    }
                    PathWriter pw;
                    pw.path = std::string(path);
                    pw.scenario = sc.name;
                    pw.running = isRunning(sc.name);
                    pw.live = false;
                    out.push_back(std::move(pw));
                }
            }
        }
    }
    return out;
}

// ---- the frame ------------------------------------------------------------------------------------

void Staging::emit(StageEventKind kind, const Run& run, const StageContext& ctx, std::string step,
                   std::string role, std::string detail) {
    const ScenarioDesc& s = desc_.scenarios[run.scenario];
    StageEvent e;
    e.kind = kind;
    e.scenario = s.name;
    e.beat = run.beat < s.beats.size() ? s.beats[run.beat].name : std::string{};
    e.step = std::move(step);
    e.role = std::move(role);
    e.detail = std::move(detail);
    e.time = ctx.time;
    if (log_.size() < logLimit_) {
        log_.push_back(e);
    }
    events_.push_back(std::move(e));
}

void Staging::finish(Run& run, const StageContext& ctx, StageEventKind why) {
    // Release everything before the flags go down, so a scenario that ended -- for any reason,
    // including a cancellation from the sequencer -- leaves no cow claimed by a shot that is over.
    // This is the whole of "do not leave the director in a permanently running/broken state".
    releaseClaims(run);
    for (const Binding& b : run.bindings) {
        if (ctx.world != nullptr) {
            if (entity::Entity* e = ctx.world->find(b.entity); e != nullptr) {
                e->clearDirectorMotion();
                e->actions().cancel(entity::Authority::Director, ctx.time);
            }
        }
    }
    run.running = false;
    run.entered = false;
    run.cues.clear();
    emit(why, run, ctx, {}, {}, {});
    run.bindings.clear();
}

void Staging::enterBeat(Run& run, const StageContext& ctx) {
    const ScenarioDesc& scenario = desc_.scenarios[run.scenario];
    const BeatDesc& beat = scenario.beats[run.beat];
    run.beatStart = ctx.time;
    run.gateOpen = false;
    run.gated = false;
    run.said = false;
    run.cues.assign(beat.cues.size(), CueRun{});
    for (CueRun& cue : run.cues) {
        cue.startedAt = ctx.time;
    }
    run.entered = true;
    emit(StageEventKind::Beat, run, ctx, {}, {}, {});

    for (const QueryDesc& query : beat.find) {
        if (runQuery(run, query, ctx)) {
            emit(StageEventKind::Bound, run, ctx, {}, query.bind, resolveName(run, query.bind));
            continue;
        }
        emit(StageEventKind::Unbound, run, ctx, {}, query.bind, {});
        // A failed find is a normal outcome, not a fault: there may simply be no cow left. It takes
        // `otherwise`, and an empty `otherwise` ends the cycle -- which leaves the scenario idle and
        // restartable rather than stuck in a beat it can never satisfy.
        run.entered = false;
        run.cues.clear();
        if (!beat.otherwise.empty()) {
            for (std::size_t i = 0; i < scenario.beats.size(); ++i) {
                if (scenario.beats[i].name == beat.otherwise) {
                    run.beat = i;
                    return;
                }
            }
        }
        releaseClaims(run);
        finish(run, ctx, StageEventKind::Finished);
        return;
    }
}

void Staging::leaveBeat(Run& run, const StageContext& ctx) {
    const ScenarioDesc& scenario = desc_.scenarios[run.scenario];
    const BeatDesc& beat = scenario.beats[run.beat];
    if (beat.release) {
        releaseClaims(run);
    }
    run.entered = false;
    run.cues.clear();
    if (!beat.then.empty()) {
        for (std::size_t i = 0; i < scenario.beats.size(); ++i) {
            if (scenario.beats[i].name == beat.then) {
                run.beat = i;
                return;
            }
        }
    }
    ++run.beat;
    if (run.beat < scenario.beats.size()) {
        return;
    }
    // A cycle. The brief's Repeat, and the place its "Maximum Abductions" is enforced.
    ++run.cycle;
    ++report_.cycles;
    emit(StageEventKind::Cycled, run, ctx, {}, {}, {});
    if (scenario.maxCycles > 0 && run.cycle >= scenario.maxCycles) {
        finish(run, ctx, StageEventKind::Finished);
        return;
    }
    run.beat = 0;
}

namespace {

// ADR-928: whether a step that began `elapsed` seconds ago has run its `duration`, allowing for the
// noise of how an instant is computed and for nothing else. A frame's instant is computed three ways
// -- `i * dt` by a trace, `k / fps` by a render's clock, `target - m * dt` counted back by a seek's
// replay (`EntityWorld::seek`) -- and they differ in the last bits, a few 1e-13 s even twenty minutes
// in. So a duration that is exactly a whole number of frames (3.5 s is 210, and 3.5 is exact as a
// float) sat on a frame boundary and the noise decided which side: the set piece lab's second
// abduction entered `depart` at 66.083 s in a play and 66.067 s after a seek to 115 s.
//
// The tolerance is 1e-10 s: a thousand times the noise, and below the rounding of any duration stored
// as a float that is not exact (0.8f is 0.8 + 1.2e-8, 2.4f is 2.4 + 9.5e-8, 1.4f is 1.4 - 2.4e-8), so
// those end on exactly the frame they always ended on. The first version allowed a microsecond, which
// swallowed that rounding and moved every such step a frame earlier -- Glowmere Valley 2's 0.8 s aim
// among them, which the ADR-623 trace digest caught.
bool reached(double elapsed, double duration) { return elapsed + 1e-10 >= duration; }

} // namespace

Staging::StepStatus Staging::advance(Run& run, CueRun& cue, const CueDesc& desc,
                                     const StepDesc& step, const StageContext& ctx) {
    const std::string_view role = step.role.empty() ? std::string_view(desc.role)
                                                    : std::string_view(step.role);
    entity::Entity* self = resolve(run, role, ctx);
    const double duration = static_cast<double>(value(run, step.duration));
    const double elapsed = ctx.time - cue.startedAt;

    switch (step.kind) {
    case StepKind::Wait:
        return reached(elapsed, duration) ? StepStatus::Done : StepStatus::Running;

    case StepKind::MoveTo: {
        if (self == nullptr) {
            return StepStatus::Failed;
        }
        glm::vec3 goal(0.0f);
        if (!resolvePoint(run, role, step, ctx, goal)) {
            return StepStatus::Failed; // the target went away mid-approach
        }
        // Horizontally only, and that is a decision rather than an oversight. The invariant a lift
        // has to keep is "the body is on the beam's axis", and the axis is vertical; the *vertical*
        // relationship is separately authored and separately reasoned about -- `aboveGround` is a
        // height over terrain, `clearance` is air under the hull, and `liftHeight` was chosen
        // (940232a) against the node origin so that the widest animal's back clears the saucer.
        // Folding a body-centre offset into y would move all three at once to fix none of them.
        const glm::vec3 placeOffset = placementOffset(*self, step.place, ctx);
        goal.x -= placeOffset.x;
        goal.z -= placeOffset.z;
        if (step.travel == Travel::Walk) {
            // Delegated to ADR-096 entirely: one `move` on the Director tier, routed, steered and
            // gaited by the layer that already does all three.
            if (!cue.issued) {
                entity::ActionDesc move;
                move.kind = entity::ActionKind::Move;
                move.name = step.name.empty() ? "move" : step.name;
                move.target.kind = entity::TargetKind::Point;
                move.target.point = goal;
                move.speed = value(run, step.speed);
                move.tolerance = value(run, step.tolerance);
                move.duration = duration;
                ctx.world->direct(self->name(), {std::move(move)}, ctx.time);
                cue.issued = true;
                return StepStatus::Running;
            }
            if (self->actions().pending(entity::Authority::Director) > 0) {
                if (actionFailed(*ctx.world, self->name(), cue.reason)) {
                    return StepStatus::Failed; // unreachable, blocked, stuck or out of time
                }
                return StepStatus::Running;
            }
            return actionFailed(*ctx.world, self->name(), cue.reason) ? StepStatus::Failed
                                                                     : StepStatus::Done;
        }

        // A director tween. `from` is captured once so the path is a lerp with easing rather than a
        // chase that decelerates for ever, and the goal is re-read every frame so a moving target
        // is followed rather than aimed at where it used to be.
        if (!cue.started) {
            cue.from = self->state().position();
            cue.span = glm::length(goal - cue.from);
            cue.started = true;
        }
        // Both knobs, and both mean something. `speed` is how fast it travels; `duration` is the
        // *least* time the move may take. A shot that says "26 m/s" and "no less than nine seconds"
        // gets a craft that crosses two hundred metres at speed and crosses twenty metres without
        // looking like it teleported -- which is the difference between the brief's "Travel Speed"
        // and its "Approach Duration / smoothing", and the reason it asked for both.
        const float speed = value(run, step.speed);
        float rate = 0.0f;
        if (speed > 0.0f) {
            rate = speed / std::max(cue.span, 0.01f);
        }
        if (duration > 0.0) {
            const auto cap = static_cast<float>(1.0 / duration);
            rate = rate > 0.0f ? std::min(rate, cap) : cap;
        }
        const bool put = rate <= 0.0f;
        if (put) {
            rate = 1.0e9f; // neither was set: put it there
        }
        // ADR-911 (amended 2026-09-27): and "put it there" is a PLACEMENT, on the step it lands --
        // declared below, where the body is given its position -- so nothing that watches the body
        // (a follow camera's filtered reference) reads it as a move from where it was.
        const bool placing = put && cue.progress < 1.0f && ctx.dt > 0.0 && cue.span > 0.0f;
        cue.progress = std::min(1.0f, cue.progress + static_cast<float>(ctx.dt) * rate);
        const float eased = smoothstep(cue.progress);
        glm::vec3 p = glm::mix(cue.from, goal, eased);

        // Never closer to the ground than the shot said. The brief's "avoid terrain collisions",
        // asked of the navigation layer's own height query rather than hoped for.
        //
        // ## Why this is weighted, and what it cost to find out (ADR-385)
        //
        // This clamp used to be `p.y = max(p.y, ground + clearance)`, applied to the position
        // written on **every** frame including the last -- while the step's completion test is
        // `cue.progress >= 1.0`, which is the *tween parameter* and not arrival. So a `MoveTo`
        // whose destination sits below the floor reported `Done` with the body parked
        // `clearance - height` metres above where the step resolved, and nothing anywhere noticed.
        // Glowmere authors `cruiseClearance` 34 against `hoverHeight` 23, so the craft finished
        // every approach 11.000 m too high, and the `Follow` in the next beat -- same destination,
        // no clearance, written straight into `DirectorMotion::position` with no easing and no
        // blend -- put it where it should already have been, in one frame. Measured: ten 11.004 m
        // teleports in 90 s of the film, two per cycle, one down as the beam lit and an equal one
        // up as the floor re-engaged on the next approach.
        //
        // The floor is therefore a constraint on the **path** and not on its ends. `4e(1-e)` is the
        // unique quadratic that is zero at both ends and one at the midpoint: nothing is tuned and
        // there is no split point to argue about. At `eased == 0` the body is left exactly where it
        // was, so a move never starts with a jump; at `eased == 1` it is left exactly on the
        // destination the step resolved, so `Done` is the truth and whatever runs next finds the
        // body already there. In between the craft arcs up to the clearance and back down, which is
        // a better flight path than a step function and never exceeds it.
        //
        // The guarantee this weakens is real and is stated rather than hidden: a move no longer
        // keeps `clearance` metres of air near its own two ends. At the start that is the altitude
        // the body already held; at the end it is the destination the shot asked for, which is the
        // one place a clearance floor has no business overruling the author.
        //
        // ## And why the floor is rate-limited, which that argument also does not predict
        //
        // `groundHeight` is not continuous. Measured on Glowmere at (-105.749, -94.734): 20.0112 m
        // on one side and 21.5492 m on the other, **1.538 m apart over 0.0008 m of ground**, with
        // the same slope either side -- a seam in the height function, not a ledge. It is not the
        // block accelerator: with `Feature::blocks` cleared the unaccelerated walk returns the same
        // two values to the last digit. So it is the world, and it is somebody else's to fix.
        //
        // What is this function's to fix is transmitting it. The floor is read from `groundHeight`
        // every frame with no memory, so crossing that seam moved the craft **1.206 m in one frame
        // on a 0.165 m step** -- the UFO twitching as it flew over a join, once in ninety seconds,
        // and `the craft never teleports` is what found it.
        //
        // The floor may therefore not move faster than a steep hill would move it. `4x` the body's
        // own travel is a slope of 76 degrees, steeper than anything this engine will fly a craft
        // over, so on continuous ground the limit is arithmetically inert; the 5 cm is so that a
        // tween which has almost stopped still converges rather than freezing its floor. Only a
        // discontinuity is caught, which is the only thing it is for.
        //
        // Carried on the cue rather than recomputed because the limit is on the *change*, and it
        // is the floor that is clamped rather than the lift: `w` is still applied afterwards, so
        // `eased == 1` still contributes exactly zero and the arrival contract below is untouched.
        const float clearance = value(run, step.clearance);
        if (clearance > 0.0f && ctx.world->navigator().valid()) {
            const float raw = ctx.world->navigator().groundHeight(flat(p)) + clearance;
            if (cue.floorY < 0.0f || cue.easedPrev < 0.0f) {
                cue.floorY = raw; // the first frame has nothing to have moved from
            } else {
                const float travelled = std::abs(eased - cue.easedPrev) * cue.span;
                const float limit = 4.0f * travelled + 0.05f;
                cue.floorY = std::clamp(raw, cue.floorY - limit, cue.floorY + limit);
            }
            cue.easedPrev = eased;
            const float w = 4.0f * eased * (1.0f - eased);
            p.y += w * std::max(0.0f, cue.floorY - p.y);
        }

        // The arrival contract, as an assertion rather than as a comment. A `MoveTo` that reports
        // `Done` is at the point it resolved; if it is not, the step fails loudly with the distance
        // in the reason, because the silent version of exactly this is the defect above. Checked
        // before the wobble, which is an authored displacement and not a failure to arrive.
        if (cue.progress >= 1.0f) {
            const float miss = glm::length(p - goal);
            if (miss > kArrivalTolerance) {
                cue.reason =
                    fmt::format("moveTo finished {:.3f} m from the point it resolved", miss);
                return StepStatus::Failed;
            }
        }

        cue.phase += ctx.dt;
        const float wobble = value(run, step.wobble);
        if (wobble > 0.0f) {
            const float rate = value(run, step.wobbleRate);
            const auto t = static_cast<float>(cue.phase) * rate * 2.0f * kPi;
            // Zero displacement at both ends of the step, by the same `4e(1-e)` envelope the
            // clearance floor uses and for the same reason. Two separate defects lived here:
            // `cos` is 1 at t = 0, so the second axis threw the body a whole `wobble` sideways on
            // the first frame; and a sway that is merely periodic is at an arbitrary phase when
            // the step *ends*, so it hands the next step a body up to `wobble` off the point both
            // of them resolved. Measured in Glowmere at 0.3 m and 0.33 m respectively. A sway that
            // starts and finishes at zero cannot do either.
            const float env = 4.0f * eased * (1.0f - eased);
            p.x += std::sin(t) * wobble * env;
            p.z += std::sin(t * 0.73f) * wobble * env;
        }

        entity::DirectorMotion motion;
        motion.active = true;
        motion.position = p;
        const glm::vec3 heading = goal - self->state().position();
        if (glm::length(glm::vec2(heading.x, heading.z)) > 0.5f) {
            const float wanted = std::atan2(heading.x, heading.z);
            const float delta = angleDelta(self->state().yaw, wanted);
            // Turn towards the destination at a bounded rate, so a craft banks into its course
            // instead of snapping onto it. 90 deg/s is a craft, not a dancer.
            const float turn = std::clamp(delta, -1.57f * static_cast<float>(ctx.dt),
                                          1.57f * static_cast<float>(ctx.dt));
            motion.yaw = self->state().yaw + turn;
            motion.hasYaw = true;
        }
        const float spin = value(run, step.spin);
        if (spin != 0.0f) {
            motion.rotation.y = std::fmod(static_cast<float>(cue.phase) * spin, 360.0f);
        }
        const float gaitSpeed = value(run, step.rate);
        if (gaitSpeed > 0.0f) {
            motion.speed = gaitSpeed;
            motion.hasSpeed = true;
        }
        if (placing) {
            self->markPlaced();
        }
        self->setDirectorMotion(motion);
        return cue.progress >= 1.0f ? StepStatus::Done : StepStatus::Running;
    }

    case StepKind::Follow: {
        if (self == nullptr) {
            return StepStatus::Failed;
        }
        glm::vec3 goal(0.0f);
        // `hold` resolves the station once and keeps it. Re-reading it every frame is what makes a
        // `follow` follow, and is exactly wrong when the thing being followed is itself taking its
        // position from this body: see the note on `StepDesc::hold`.
        if (step.hold && cue.started) {
            goal = cue.from;
        } else {
            if (!resolvePoint(run, role, step, ctx, goal)) {
                return StepStatus::Failed;
            }
            if (step.hold) {
                cue.from = goal;
                cue.started = true;
            }
        }
        const glm::vec3 placeOffset = placementOffset(*self, step.place, ctx);
        goal.x -= placeOffset.x;
        goal.z -= placeOffset.z;
        cue.phase += ctx.dt;
        glm::vec3 p = goal;
        const float wobble = value(run, step.wobble);
        if (wobble > 0.0f) {
            const float wrate = value(run, step.wobbleRate);
            const auto t = static_cast<float>(cue.phase) * wrate * 2.0f * kPi;
            // `sin` on both axes and the same `4e(1-e)` envelope `MoveTo` uses, for the same two
            // reasons: `cos` is 1 at t = 0, so a `follow` with any wobble displaced the body a
            // whole `wobble` sideways on its very first frame; and a sway that is merely periodic
            // leaves the body at an arbitrary phase when the step ends. In Glowmere both fired
            // twice a cycle -- at the start of `beam`, and again at the start of `abduct`, whose
            // fresh `CueRun` resets the phase to zero under a body the previous step had left
            // 0.33 m out. A `follow` with no duration has no envelope to be on and keeps the plain
            // sway, which is what "hold this station indefinitely" should do.
            const float env = duration > 0.0
                                  ? 4.0f * static_cast<float>(elapsed / duration)
                                        * (1.0f - static_cast<float>(elapsed / duration))
                                  : 1.0f;
            p.x += std::sin(t) * wobble * std::clamp(env, 0.0f, 1.0f);
            p.z += std::sin(t * 0.73f) * wobble * std::clamp(env, 0.0f, 1.0f);
        }
        const float clearance = value(run, step.clearance);
        if (clearance > 0.0f && ctx.world->navigator().valid()) {
            p.y = std::max(p.y, ctx.world->navigator().groundHeight(flat(p)) + clearance);
        }
        entity::DirectorMotion motion;
        motion.active = true;
        motion.position = p;
        const float spin = value(run, step.spin);
        if (spin != 0.0f) {
            motion.rotation.y = std::fmod(static_cast<float>(cue.phase) * spin, 360.0f);
        }
        const float rate = value(run, step.rate);
        if (rate > 0.0f) {
            motion.speed = rate;
            motion.hasSpeed = true;
        }
        self->setDirectorMotion(motion);
        return reached(elapsed, duration) ? StepStatus::Done : StepStatus::Running;
    }

    case StepKind::LookAt: {
        if (self == nullptr) {
            return StepStatus::Failed;
        }
        glm::vec3 goal(0.0f);
        if (!resolvePoint(run, role, step, ctx, goal)) {
            return StepStatus::Failed;
        }
        const glm::vec3 d = goal - self->state().position();
        if (glm::length(glm::vec2(d.x, d.z)) < 1e-3f) {
            return StepStatus::Done;
        }
        const float wanted = std::atan2(d.x, d.z);
        const float delta = angleDelta(self->state().yaw, wanted);
        const float turnRate = value(run, step.rate) > 0.0f ? value(run, step.rate) / kDegrees : 1.57f;
        const float turn = std::clamp(delta, -turnRate * static_cast<float>(ctx.dt),
                                      turnRate * static_cast<float>(ctx.dt));
        // Keeps whatever hold the director already had on this body -- a `lookAt` turns a head, it
        // does not move a craft -- and takes one over at wherever the body is when it has none.
        entity::DirectorMotion motion = self->directorMotion();
        if (!motion.active) {
            motion.position = self->state().position();
        }
        motion.active = true;
        motion.yaw = self->state().yaw + turn;
        motion.hasYaw = true;
        self->setDirectorMotion(motion);
        const bool aimed = std::abs(delta) < 0.05f;
        if (duration > 0.0) {
            return reached(elapsed, duration) ? StepStatus::Done : StepStatus::Running;
        }
        return aimed ? StepStatus::Done : StepStatus::Running;
    }

    case StepKind::Play: {
        if (self == nullptr) {
            return StepStatus::Failed;
        }
        // An activity name, never a clip name -- the same indirection ADR-096 insists on, through
        // the same `EntityDesc::clips` table, so one cue drives an alien, a deer and a cow.
        if (!cue.issued) {
            entity::ActionDesc pose;
            pose.kind = entity::ActionKind::Pose;
            pose.name = step.name.empty() ? "play" : step.name;
            pose.activity = step.activity;
            pose.duration = duration;
            ctx.world->direct(self->name(), {std::move(pose)}, ctx.time);
            cue.issued = true;
        }
        if (duration <= 0.0) {
            return StepStatus::Done;
        }
        return reached(elapsed, duration) ? StepStatus::Done : StepStatus::Running;
    }

    case StepKind::Show:
    case StepKind::Hide: {
        const std::string path = parameterPath(run, role, step.target, ctx);
        if (path.empty()) {
            return StepStatus::Failed;
        }
        // ADR-911 (amended 2026-09-27): a body shown again after it was hidden is PLACED. It
        // re-enters the picture where it now is, and nothing it did out of sight -- GV3's saucer
        // reaching its flyby's entry point in three frames, an animal set down after it was retired
        // -- is motion anyone saw. The role's own visibility only (a show aimed at another of its
        // parameters places nothing), and only from hidden: showing what is already drawn places
        // nothing.
        if (step.kind == StepKind::Show && self != nullptr && (step.target.empty() || step.target == "visible") &&
            ctx.params != nullptr) {
            if (const params::IParameter* shown = ctx.params->find(path);
                shown != nullptr && shown->baseComponent(0) < 0.5f) {
                self->markPlaced();
            }
        }
        writeParameter(run, role, path, step.kind == StepKind::Show ? 1.0f : 0.0f, ctx, step.component);
        return StepStatus::Done;
    }

    case StepKind::Set: {
        const std::string path = parameterPath(run, role, step.target, ctx);
        if (path.empty()) {
            return StepStatus::Failed;
        }
        const float to = value(run, step.to);
        if (duration <= 0.0) {
            writeParameter(run, role, path, to, ctx, step.component);
            return StepStatus::Done;
        }
        if (!cue.started) {
            cue.started = true;
            if (step.hasFrom) {
                cue.span = value(run, step.from);
            } else if (ctx.params != nullptr) {
                const params::IParameter* p = ctx.params->find(path);
                const auto c = static_cast<std::size_t>(std::max(step.component, 0));
                cue.span = p != nullptr && c < p->componentCount() ? p->baseComponent(c) : to;
            } else {
                cue.span = to;
            }
        }
        const auto u = static_cast<float>(std::clamp(elapsed / duration, 0.0, 1.0));
        writeParameter(run, role, path, glm::mix(cue.span, to, step.ease ? smoothstep(u) : u), ctx,
                       step.component);
        return u >= 1.0f ? StepStatus::Done : StepStatus::Running;
    }

    case StepKind::Actions: {
        if (self == nullptr) {
            return StepStatus::Failed;
        }
        if (!cue.issued) {
            ctx.world->direct(self->name(), step.actions, ctx.time);
            cue.issued = true;
            return StepStatus::Running;
        }
        if (self->actions().pending(entity::Authority::Director) > 0) {
            if (duration > 0.0 && reached(elapsed, duration)) {
                self->actions().cancel(entity::Authority::Director, ctx.time);
                return StepStatus::Done;
            }
            if (actionFailed(*ctx.world, self->name(), cue.reason)) {
                return StepStatus::Failed;
            }
            return StepStatus::Running;
        }
        return actionFailed(*ctx.world, self->name(), cue.reason) ? StepStatus::Failed
                                                                  : StepStatus::Done;
    }

    case StepKind::Attach: {
        if (self == nullptr) {
            return StepStatus::Failed;
        }
        const std::string what = resolveName(run, step.toRole);
        if (what.empty()) {
            return StepStatus::Failed;
        }
        return self->attach(what, step.socket) ? StepStatus::Done : StepStatus::Failed;
    }

    case StepKind::Detach: {
        if (self == nullptr) {
            return StepStatus::Failed;
        }
        const std::string what = resolveName(run, step.toRole);
        if (what.empty()) {
            return StepStatus::Failed;
        }
        self->detach(what);
        return StepStatus::Done;
    }

    case StepKind::Release: {
        const std::string name = resolveName(run, role);
        claims_.erase(std::remove_if(claims_.begin(), claims_.end(),
                                     [&](const Claim& c) { return c.entity == name; }),
                      claims_.end());
        if (self != nullptr) {
            self->clearDirectorMotion();
        }
        return StepStatus::Done;
    }

    case StepKind::Retire: {
        const std::string name = resolveName(run, role);
        if (name.empty()) {
            return StepStatus::Failed;
        }
        if (self != nullptr) {
            // ADR-934: and out of the world. Before, the body was put back under its own behaviours
            // and hidden -- and so grazed on unseen, in the crowd other bodies walk round and in
            // their senses: on GV3 the four animals the set pieces took walked 39-137 m unseen, and
            // the aliens chose to go to them seven times. It is held where it was taken, and
            // nothing is simulated for it again. Its director motion
            // and Director-tier orders are dropped all the same: nothing left holding a claim on it.
            self->clearDirectorMotion();
            self->actions().cancel(entity::Authority::Director, ctx.time);
            if (ctx.world != nullptr) {
                (void)ctx.world->retire(name);
            }
            const std::string hidePath = parameterPath(run, role, {}, ctx);
            // And put back every parameter this scenario drove *through this role*, to the value it
            // held before the scenario first touched it, before hiding it (ADR-385).
            //
            // A retired body is gone for good, so whatever an effect left on it is a photograph of
            // one run that nothing will ever clear. That was harmless while the only thing a
            // scenario wrote was `visible`, and stopped being harmless the moment one of them was
            // `opacity`: the fade ends at 0, the node stays promoted into the blend pipeline for
            // the rest of the film, and a save taken afterwards ships an animal that is invisible
            // twice over. Measured: 3,615 frames of 5,400 still carrying a retired body in `Blend`,
            // which is what the control arm of "the fade reaches the flattened scene and is given
            // back" was built to catch, and did, on its first run.
            restoreWritten(run, name, hidePath, ctx);
            writeParameter(run, role, hidePath, 0.0f, ctx);
        }
        claims_.erase(std::remove_if(claims_.begin(), claims_.end(),
                                     [&](const Claim& c) { return c.entity == name; }),
                      claims_.end());
        if (!isRetired(name)) {
            retired_.push_back(name);
            ++report_.retired;
            needSearch_ = true;
            emit(StageEventKind::Retired, run, ctx, step.name, std::string(role), name);
        }
        return StepStatus::Done;
    }

    case StepKind::Return: {
        // ADR-984. A set piece that gives its subject back: GV3's drummer, lifted from his kit on the
        // riser, is behind it again once no shot sees the kit. Put where this run BOUND it, in the
        // place and facing it had then -- one frame, a placement (ADR-911), so nothing that watches
        // the body reads the jump as motion -- with every parameter the scenario drove through the role
        // given back (the dissolve's `opacity` among them), and held there without a speed, so the
        // gait comes to rest on the body's own clips. The hold ends when the scenario releases it
        // (`release`, or its end), which leaves the body where it now stands.
        if (self == nullptr) {
            return StepStatus::Failed;
        }
        const std::string name = resolveName(run, role);
        const Binding* home = nullptr;
        for (const Binding& b : run.bindings) {
            if (b.role == role && b.entity == name && b.hasHome) {
                home = &b;
            }
        }
        if (home == nullptr) {
            cue.reason = fmt::format("return: role '{}' was not bound to a body this run can put back", role);
            return StepStatus::Failed;
        }
        if (!cue.started) {
            cue.started = true;
            self->actions().cancel(entity::Authority::Director, ctx.time);
            restoreWritten(run, name, {}, ctx);
            self->markPlaced();
        }
        entity::DirectorMotion motion;
        motion.active = true;
        motion.position = home->home;
        motion.yaw = home->homeYaw;
        motion.hasYaw = true;
        self->setDirectorMotion(motion);
        return StepStatus::Done;
    }
    }
    return StepStatus::Done;
}

void Staging::restoreWritten(const Run& run, const std::string& name, const std::string& except,
                             const StageContext& ctx) {
    // `written_` already holds the base of everything this director wrote and which role resolved it,
    // so this replays a record that existed rather than adding a second list of parameter names the
    // director has to know by heart.
    if (ctx.params == nullptr) {
        return;
    }
    const std::string& holder = desc_.scenarios[run.scenario].name;
    for (const Written& w : written_) {
        // By the BODY, not by the role: `target` binds a different animal every cycle.
        if (w.scenario != holder || w.entity != name || (!except.empty() && w.path == except)) {
            continue;
        }
        if (params::IParameter* p = ctx.params->find(w.path); p != nullptr) {
            const std::vector<float> authored = params::authoredOf(*p, w.base, w.last);
            for (std::size_t c = 0; c < authored.size(); ++c) {
                writeBase(*p, c, authored[c]);
            }
        }
    }
}

// ---- "has it actually stopped?" ------------------------------------------------------------------
//
// The frame-to-frame distance the body covered, over the frame's own dt. Two deliberate answers at
// the edges, and both of them are "not still":
//
//  * a body nothing has seen before has no previous frame, so it returns `infinity`. A gate that
//    opened on the first frame of a beat -- before anything had moved at all -- would be a gate
//    that always opened, which is a probe that cannot fail (ADR-182).
//  * a frame with `dt == 0` (the first frame of a run, and every frame of a paused editor) also
//    returns `infinity`, because a distance divided by no time is not a speed and guessing zero
//    would let a paused playhead satisfy an invariant about motion.
float Staging::measuredSpeed(const entity::Entity& e, const StageContext& ctx) const {
    if (ctx.dt <= 0.0) {
        return std::numeric_limits<float>::infinity();
    }
    for (const Seen& s : seen_) {
        if (s.entity == e.name()) {
            return glm::length(e.state().position() - s.position) / static_cast<float>(ctx.dt);
        }
    }
    return std::numeric_limits<float>::infinity();
}

void Staging::rememberPositions(const Run& run, const StageContext& ctx) {
    for (const Binding& b : run.bindings) {
        const entity::Entity* e = ctx.world->find(b.entity);
        if (e == nullptr) {
            continue;
        }
        bool found = false;
        for (Seen& s : seen_) {
            if (s.entity == b.entity) {
                s.position = e->state().position();
                s.time = ctx.time;
                found = true;
                break;
            }
        }
        if (!found) {
            seen_.push_back(Seen{b.entity, e->state().position(), ctx.time});
        }
    }
}

void Staging::update(const StageContext& ctx) {
    // ADR-930: the beats the previous update entered, taken before this one forgets them, so a
    // scenario cued on another's beat hears it now.
    lastBeats_.clear();
    for (const StageEvent& e : events_) {
        if (e.kind == StageEventKind::Beat) {
            lastBeats_.push_back(e.scenario + "/" + e.beat);
        }
    }
    events_.clear();
    late_.clear();
    if (desc_.scenarios.empty() || ctx.world == nullptr) {
        return;
    }
    if (ctx.bus != idsFor_) {
        for (Run& run : runs_) {
            run.startId.reset();
            run.stopId.reset();
        }
        idsFor_ = ctx.bus;
    }
    // One published state per scenario, every frame, whether it runs or not -- an overlay that had
    // to distinguish "not running" from "the director did not get as far as saying" would be an
    // overlay reading a stale frame and not knowing it.
    states_.assign(desc_.scenarios.size(), SequenceState{});
    for (std::size_t i = 0; i < desc_.scenarios.size(); ++i) {
        states_[i].scenario = desc_.scenarios[i].name;
        states_[i].time = ctx.time;
        states_[i].running = runs_[i].running;
        states_[i].cycle = runs_[i].cycle;
        states_[i].maxCycles = desc_.scenarios[i].maxCycles;
    }
    lastWorld_ = ctx.world;
    lastParams_ = ctx.params;
    bool any = false;
    for (std::size_t i = 0; i < runs_.size(); ++i) {
        const ScenarioDesc& s = desc_.scenarios[i];
        if (!runs_[i].running && s.autoStart && runs_[i].cycle == 0 && runs_[i].bindings.empty() &&
            !runs_[i].entered) {
            start(s.name, ctx.time);
        }
        // The signal seam. Read before the cues run, so a scenario cued on the beat starts on the
        // frame the beat fired rather than the one after it.
        {
            // Names resolved once and cached, the same way a behaviour resolves a signal: the bus
            // is an id-indexed array and a name lookup per scenario per frame would be paying for
            // a string hash to read a byte.
            const auto fired = [&](const std::string& name, std::optional<signals::SignalId>& id) {
                if (name.empty()) {
                    return false;
                }
                // ADR-930: another scenario's beat, from this director's own last frame -- exact in
                // a seek's replay, which a bus event is not guaranteed to be.
                if (std::find(lastBeats_.begin(), lastBeats_.end(), name) != lastBeats_.end()) {
                    return true;
                }
                if (ctx.bus == nullptr) {
                    return false;
                }
                if (!id.has_value()) {
                    id = ctx.bus->find(name);
                    if (!id.has_value()) {
                        return false;
                    }
                }
                return *id < ctx.bus->size() && ctx.bus->event(*id);
            };
            if (runs_[i].running && fired(s.stopOn, runs_[i].stopId)) {
                stop(s.name, ctx.time);
            }
            if (!runs_[i].running && fired(s.startOn, runs_[i].startId)) {
                start(s.name, ctx.time);
            }
        }
        any = any || runs_[i].running;
    }
    if (!any) {
        return;
    }
    refreshCandidates(ctx);

    for (Run& run : runs_) {
        if (!run.running) {
            continue;
        }
        const ScenarioDesc& scenario = desc_.scenarios[run.scenario];
        // The actor is bound once per cycle rather than once per scenario, so a scenario whose
        // actor is chosen by a `find` works the same way as one that names it.
        if (!scenario.actor.empty()) {
            for (const ActorDesc& a : desc_.actors) {
                if (a.name == scenario.actor) {
                    bindRole(run, "actor", a.driven(), a.name);
                    break;
                }
            }
        }
        // A beat may be entered, resolved and left within one update -- a `find` that fails takes
        // its `otherwise` immediately -- so this is a loop with a bound rather than an `if`. The
        // bound is the beat count: a scenario cannot visit more beats in one frame than it has.
        std::size_t guard = scenario.beats.size() + 1;
        while (run.running && !run.entered && guard-- > 0) {
            // ADR-928: a beat with a clock waits for it. Checked here, at the one place a beat is
            // entered, so `start`, `trigger`, `then` and `otherwise` all respect it. The microsecond
            // is float noise on a frame instant computed as `i / fps`: it can only let a beat in on
            // the frame whose instant IS the second asked for, never a frame before it.
            if (run.beat < scenario.beats.size()) {
                const BeatDesc& next = scenario.beats[run.beat];
                if (next.startAt.bound() || next.startAt.literal > 0.0f) {
                    if (ctx.time + 1e-6 < static_cast<double>(value(run, next.startAt))) {
                        break;
                    }
                }
            }
            enterBeat(run, ctx);
        }
        if (!run.running || !run.entered) {
            continue;
        }

        const BeatDesc& beat = scenario.beats[run.beat];

        // ---- the gate (ADR-385) -------------------------------------------------------------
        //
        // While a role this beat declared has not actually stopped, nothing in the beat runs and
        // nothing in it ages: every cue's `startedAt` moves with the clock, so a beat held for two
        // seconds still gets its full authored durations afterwards rather than losing them to the
        // wait. Held before the cues rather than inside them because it is a property of the
        // *state transition* and not of any one step -- the whole beat is the thing that has not
        // started.
        if (!beat.stillRoles.empty() && !run.gateOpen) {
            const float limit = value(run, beat.stillSpeed);
            bool moving = false;
            std::string who;
            for (const std::string& role : beat.stillRoles) {
                const entity::Entity* body = resolve(run, role, ctx);
                if (body == nullptr) {
                    continue; // a role that is not bound cannot be moving; the cues will say so
                }
                const float speed = measuredSpeed(*body, ctx);
                if (speed > limit) {
                    moving = true;
                    who = fmt::format("{} at {:.3f} m/s", body->name(), speed);
                    break;
                }
            }
            if (moving) {
                // Both of the loop's tail calls, because the `continue` below skips it -- and a
                // gated frame is precisely the frame an overlay most needs published.
                run.gated = true;
                publishState(run, ctx);
                rememberPositions(run, ctx);
                for (CueRun& cue : run.cues) {
                    cue.startedAt = ctx.time;
                }
                ++report_.gated;
                if (!run.said) {
                    run.said = true;
                    emit(StageEventKind::Waiting, run, ctx, {}, beat.stillRoles.front(), who);
                }
                continue;
            }
            run.gated = false;
            run.said = false;
            run.gateOpen = true;
        }

        bool allDone = true;
        for (std::size_t c = 0; c < beat.cues.size() && c < run.cues.size(); ++c) {
            CueRun& cue = run.cues[c];
            const CueDesc& cueDesc = beat.cues[c];
            if (cue.done) {
                continue;
            }
            // A cue advances at most one step per frame boundary: a step that finishes this frame
            // hands over to the next one on the next frame, which keeps a cue's cost bounded and
            // makes "how many frames did this take" a number a test can assert on.
            if (cue.step >= cueDesc.steps.size()) {
                cue.done = true;
                continue;
            }
            const StepDesc& step = cueDesc.steps[cue.step];
            const StepStatus status = advance(run, cue, cueDesc, step, ctx);
            if (status == StepStatus::Running) {
                allDone = false;
                continue;
            }
            if (status == StepStatus::Failed) {
                ++report_.stepsFailed;
                emit(StageEventKind::StepFailed, run, ctx,
                     step.name.empty() ? stepKindName(step.kind) : step.name,
                     step.role.empty() ? cueDesc.role : step.role,
                     cue.reason.empty() ? std::string("failed") : cue.reason);
                // A failed step ends its cue rather than the scenario: the other cues still finish,
                // the beat still ends, and the next beat still runs. A director that stopped dead
                // the first time a target moved would be a director nobody could ship.
                cue.done = true;
                continue;
            }
            ++report_.stepsDone;
            emit(StageEventKind::StepDone, run, ctx,
                 step.name.empty() ? stepKindName(step.kind) : step.name,
                 step.role.empty() ? cueDesc.role : step.role, {});
            ++cue.step;
            cue.started = false;
            cue.issued = false;
            cue.progress = 0.0f;
            cue.phase = 0.0;
            cue.reason.clear();
            cue.startedAt = ctx.time;
            if (cue.step >= cueDesc.steps.size()) {
                cue.done = true;
            } else {
                allDone = false;
            }
        }
        if (allDone) {
            leaveBeat(run, ctx);
        }
        // After the decisions, never before them: `measuredSpeed` compares against the *previous*
        // frame, and a record taken first would be comparing a body with itself and calling
        // everything still.
        // Before the record, because `measuredSpeed` compares against the previous frame and
        // `rememberPositions` is what makes this frame the previous one. Published after the
        // decisions and before the bookkeeping is the only window in which both halves are true.
        publishState(run, ctx);
        rememberPositions(run, ctx);
    }
}

// The overlay's reading of the frame (ADR-385). Built after every decision, so what it reports is
// what the frame actually did rather than what it was about to do. Costs one small vector per
// scenario per frame and is the only thing in this file that exists for a human rather than for the
// simulation -- which is why it is a separate pass and not a field somebody has to remember to set.
void Staging::publishState(const Run& run, const StageContext& ctx) {
    {
        const ScenarioDesc& scenario = desc_.scenarios[run.scenario];
        SequenceState st;
        st.scenario = scenario.name;
        st.running = run.running;
        st.time = ctx.time;
        st.cycle = run.cycle;
        st.maxCycles = scenario.maxCycles;
        st.gated = run.gated;
        st.beatStart = run.beatStart;
        // The same answer `Staging::beat()` gives, deliberately: an overlay and a test that
        // disagreed about which beat is running would be two readings of one fact.
        if (run.running && run.beat < scenario.beats.size()) {
            const BeatDesc& beat = scenario.beats[run.beat];
            st.beat = beat.name;
            if (run.gated && !beat.stillRoles.empty()) {
                for (const std::string& role : beat.stillRoles) {
                    if (const entity::Entity* body = resolve(run, role, ctx); body != nullptr) {
                        st.gatedOn = fmt::format("{} at {:.3f} m/s", body->name(),
                                                 measuredSpeed(*body, ctx));
                        break;
                    }
                }
            }
            for (std::size_t c = 0; c < beat.cues.size() && c < run.cues.size(); ++c) {
                const CueDesc& cueDesc = beat.cues[c];
                const CueRun& cue = run.cues[c];
                CueState cs;
                cs.role = cueDesc.role;
                cs.index = cue.step;
                cs.steps = cueDesc.steps.size();
                cs.done = cue.done;
                cs.elapsed = ctx.time - cue.startedAt;
                cs.progress = cue.progress;
                if (cue.step < cueDesc.steps.size()) {
                    const StepDesc& step = cueDesc.steps[cue.step];
                    cs.kind = stepKindName(step.kind);
                    cs.step = step.name.empty() ? cs.kind : step.name;
                    cs.duration = static_cast<double>(value(run, step.duration));
                    // A `set` and a `wait` have no tween parameter; their progress is the clock.
                    if (cs.progress <= 0.0f && cs.duration > 0.0) {
                        cs.progress = static_cast<float>(
                            std::clamp(cs.elapsed / cs.duration, 0.0, 1.0));
                    }
                }
                const std::string_view role =
                    cs.role.empty() ? std::string_view() : std::string_view(cs.role);
                if (const entity::Entity* body = resolve(run, role, ctx); body != nullptr) {
                    cs.entity = body->name();
                    cs.position = body->state().position();
                    const float measured = measuredSpeed(*body, ctx);
                    cs.speed = std::isfinite(measured) ? measured : 0.0f;
                }
                st.cues.push_back(std::move(cs));
            }
        }
        // One entry per scenario, in scenario order, replacing the previous frame's.
        if (run.scenario < states_.size()) {
            states_[run.scenario] = std::move(st);
        }
    }
}

void Staging::reset(entity::EntityWorld* world, params::ParameterSet* params) {
    StageContext ctx;
    ctx.world = world;
    ctx.params = params;
    for (Run& run : runs_) {
        if (run.running) {
            finish(run, ctx, StageEventKind::Cancelled);
        }
        run.beat = 0;
        run.entered = false;
        run.cycle = 0;
        run.gated = false;
        run.said = false;
        run.gateOpen = false;
        run.cues.clear();
        run.bindings.clear();
        const ScenarioDesc& s = desc_.scenarios[run.scenario];
        const std::uint32_t seed =
            s.seed != 0 ? s.seed : nameSeed(s.name);
        run.rng = Rng(seed);
    }
    // The previous frame every `stillRoles` gate is measured against. A seek that kept it would
    // measure a body's speed between two frames the playhead never played consecutively, and the
    // gate would open or hold on an arithmetic accident (ADR-091: a scrubbed frame must not depend
    // on how the playhead got there).
    seen_.clear();
    late_.clear();
    // Put every parameter this director wrote back to the value the scene authored. Without this a
    // seek would leave the beam lit and the cow invisible, and the frame would depend on how the
    // playhead got there -- the defect ADR-093 exists to record.
    if (params != nullptr) {
        for (const Written& w : written_) {
            if (params::IParameter* p = params->find(w.path); p != nullptr) {
                // ADR-3276: a value somebody set while it ran is theirs, and stays.
                params::setBaseOf(*p, params::authoredOf(*p, w.base, w.last));
            }
        }
    }
    written_.clear();
    claims_.clear();
    retired_.clear();
    events_.clear();
    lastBeats_.clear();
    log_.clear();
    problems_.clear();
    report_ = StageReport{};
    needSearch_ = true;
    lastSearch_ = -1.0e30;
}


std::set<std::string> scenarioOwnedNodes(
    const StagingDesc& staging,
    const std::function<std::string(const std::string&)>& nodeOf,
    const std::function<std::vector<std::string>(const std::string&)>& tagsOf,
    const std::vector<std::string>& everyEntity) {
    std::set<std::string> owned;
    std::set<std::string> tags;
    for (const ActorDesc& actor : staging.actors) {
        owned.insert(actor.driven());
        for (const ActorPart& part : actor.parts) {
            owned.insert(part.entity);
        }
    }
    for (const ScenarioDesc& scenario : staging.scenarios) {
        for (const BeatDesc& beat : scenario.beats) {
            for (const QueryDesc& query : beat.find) {
                if (!query.tag.empty()) {
                    tags.insert(query.tag);
                }
                if (!query.name.empty()) {
                    owned.insert(query.name);
                }
            }
        }
    }
    // A tag names a set rather than a member, so the only way to answer "what could this bind" is
    // to ask every entity. Cheap, and done once per save rather than per frame.
    if (!tags.empty()) {
        for (const std::string& name : everyEntity) {
            for (const std::string& tag : tagsOf(name)) {
                if (tags.count(tag) != 0) {
                    owned.insert(name);
                    break;
                }
            }
        }
    }
    std::set<std::string> nodes;
    for (const std::string& name : owned) {
        nodes.insert(nodeOf(name));
    }
    return nodes;
}

} // namespace avgen::stage
