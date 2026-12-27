#include "entity/action.hpp"

#include "entity/entity.hpp"
#include "entity/nav_grid.hpp"

#include <algorithm>
#include <cmath>

namespace avgen::entity {
namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kDegrees = 180.0f / kPi;
// The `move` verb's turn rate when the body authors none: ~140 deg/s, wander's default (ADR-908
// made it a default rather than the only answer).
constexpr float kMoveTurnRate = 2.45f;
// The heading error, in radians (about 6 degrees), above which a walk-through mover checks the way it
// is actually travelling before it walks it (ADR-908). Below it the heading is the way the steering
// fan checked, to within the fan's own resolution.
constexpr float kHeadingCheck = 0.1f;
// ADR-932: what a `move` that went as near as it could says when it gets there. A failure, so the
// action tier's every reader hears "it did not arrive": staging's step fails, no `onComplete` fires,
// and a decider remembers the errand as one it could not do.
constexpr const char* kCannotReach = "unreachable: no way across to it; went as near as it could";
// ADR-936: how near a corner of a route round the water a walker comes before it takes the next leg,
// at least: half the navigation grid's four-metre cell, which is how far a corner the planner chose
// can be from the water it chose it to avoid. A body that turns on a circle takes two of its circles.
constexpr float kLegReach = 2.0f;

// ADR-936: what is left of a route from `from` -- to the waypoint being walked to, and every leg
// after it. Generic in the progress record, which is the queue's own.
template <typename Progress>
float routeLeft(const Progress& progress, glm::vec2 from) {
    float left = 0.0f;
    glm::vec2 at = from;
    for (std::size_t i = progress.waypoint; i < progress.waypoints.size(); ++i) {
        left += glm::length(progress.waypoints[i] - at);
        at = progress.waypoints[i];
    }
    return left;
}

// ADR-944: how far short of its tolerance a walk holds behind a goal that is moving off. The move's
// braking asks for no more speed than stops the body at `tolerance` from the goal (v = sqrt(2 a d)),
// so behind a goal receding at v it settles v^2 / 2a short of it -- plus the step the goal takes
// before the arrival test reads it -- and a walk after a body that is walking on, however slowly,
// never arrives. `moved` is how far the goal went since the last step. The recession counts only up
// to the walker's own pace, the fastest it could follow. A goal that is still, or coming nearer,
// leaves no gap: every walk to a place, and to a body standing, arrives exactly as before.
float trailingGap(glm::vec2 moved, glm::vec2 toGoal, float distance, float pace, float decel, double dt) {
    if (dt <= 0.0 || distance <= 1e-4f) {
        return 0.0f;
    }
    const float step = static_cast<float>(dt);
    const float receding = std::min(glm::dot(moved, toGoal / distance) / step, pace);
    if (receding <= 0.0f) {
        return 0.0f;
    }
    return receding * receding / (2.0f * std::max(decel, 0.1f)) + receding * step;
}

// ADR-932: from a cell centre of the walker's region, straight on toward the goal it cannot reach,
// every half metre for at most one cell, as far as the ground stays walkable -- and, with `dry`, dry
// -- so the body walks to the water's edge rather than to the middle of the last dry cell, up to a
// cell's width short of it, and a walker that may wade still stops on the bank.
glm::vec2 edgeToward(const Navigator& nav, glm::vec2 from, glm::vec2 to, float reach, bool dry) {
    const glm::vec2 d = to - from;
    const float length = glm::length(d);
    if (length < 1e-3f) {
        return from;
    }
    const glm::vec2 way = d / length;
    const float limit = std::min(reach, length);
    glm::vec2 last = from;
    for (float s = 0.5f; s <= limit + 1e-4f; s += 0.5f) {
        const glm::vec2 p = from + way * s;
        const NavSample here = nav.sample(p);
        if (!here.navigable || (dry && here.waterDepth > 0.0f)) {
            break;
        }
        last = p;
    }
    return last;
}

// Signed shortest angular distance from `from` to `to`, in radians.
float angleDelta(float from, float to) {
    float d = to - from;
    while (d > kPi) {
        d -= 2.0f * kPi;
    }
    while (d < -kPi) {
        d += 2.0f * kPi;
    }
    return d;
}

glm::vec2 flat(glm::vec3 p) { return glm::vec2(p.x, p.z); }

float readFloat(const nlohmann::json& j, const char* key, float fallback) {
    return j.contains(key) && j[key].is_number() ? j[key].get<float>() : fallback;
}
double readDouble(const nlohmann::json& j, const char* key, double fallback) {
    return j.contains(key) && j[key].is_number() ? j[key].get<double>() : fallback;
}
bool readBool(const nlohmann::json& j, const char* key, bool fallback) {
    return j.contains(key) && j[key].is_boolean() ? j[key].get<bool>() : fallback;
}
std::string readString(const nlohmann::json& j, const char* key) {
    return j.contains(key) && j[key].is_string() ? j[key].get<std::string>() : std::string{};
}

Result<std::vector<Condition>> conditionsFromJson(const nlohmann::json& j) {
    std::vector<Condition> out;
    if (!j.is_array()) {
        return fail("'conditions' must be an array");
    }
    for (const auto& item : j) {
        if (!item.is_object() || !item.contains("property") || !item["property"].is_string()) {
            return fail("every condition needs a string 'property'");
        }
        Condition c;
        c.property = item["property"].get<std::string>();
        c.on = readString(item, "on");
        if (item.contains("test") && item["test"].is_string()) {
            const auto test = testFromName(item["test"].get<std::string>());
            if (!test) {
                return fail("unknown condition test '{}'", item["test"].get<std::string>());
            }
            c.test = *test;
        }
        c.value = readFloat(item, "value", 0.0f);
        out.push_back(std::move(c));
    }
    return out;
}

nlohmann::json conditionsToJson(const std::vector<Condition>& conditions) {
    nlohmann::json out = nlohmann::json::array();
    for (const Condition& c : conditions) {
        nlohmann::json item = nlohmann::json::object();
        item["property"] = c.property;
        if (!c.on.empty()) {
            item["on"] = c.on;
        }
        item["test"] = testName(c.test);
        if (c.test != Test::Set && c.test != Test::Clear) {
            item["value"] = c.value;
        }
        out.push_back(std::move(item));
    }
    return out;
}

// "set": { "headphones": 1 } for the common case, or an array when an effect names another entity.
Result<std::vector<PropertySet>> setsFromJson(const nlohmann::json& j) {
    std::vector<PropertySet> out;
    if (j.is_object()) {
        for (const auto& [key, value] : j.items()) {
            if (!value.is_number()) {
                return fail("'set': '{}' must be a number", key);
            }
            out.push_back(PropertySet{key, {}, value.get<float>()});
        }
        return out;
    }
    if (!j.is_array()) {
        return fail("'set' must be an object or an array");
    }
    for (const auto& item : j) {
        if (!item.is_object() || !item.contains("property") || !item["property"].is_string()) {
            return fail("every 'set' entry needs a string 'property'");
        }
        out.push_back(PropertySet{item["property"].get<std::string>(), readString(item, "on"),
                                  readFloat(item, "value", 1.0f)});
    }
    return out;
}

nlohmann::json setsToJson(const std::vector<PropertySet>& sets) {
    // The readable spelling survives the round trip whenever nothing needs `on`.
    const bool simple = std::all_of(sets.begin(), sets.end(),
                                    [](const PropertySet& s) { return s.on.empty(); });
    if (simple) {
        nlohmann::json out = nlohmann::json::object();
        for (const PropertySet& s : sets) {
            out[s.property] = s.value;
        }
        return out;
    }
    nlohmann::json out = nlohmann::json::array();
    for (const PropertySet& s : sets) {
        nlohmann::json item = nlohmann::json::object();
        item["property"] = s.property;
        if (!s.on.empty()) {
            item["on"] = s.on;
        }
        item["value"] = s.value;
        out.push_back(std::move(item));
    }
    return out;
}

} // namespace

// ---- names -----------------------------------------------------------------------------------

const char* routeStatusName(RouteStatus status) {
    switch (status) {
    case RouteStatus::Ready: return "ready";
    case RouteStatus::Pending: return "pending";
    case RouteStatus::Unreachable: return "unreachable";
    case RouteStatus::Nearest: return "nearest";
    }
    return "?";
}

const char* targetKindName(TargetKind kind) {
    switch (kind) {
    case TargetKind::None: return "none";
    case TargetKind::Point: return "point";
    case TargetKind::EntityRef: return "entity";
    case TargetKind::Node: return "node";
    case TargetKind::Interaction: return "interaction";
    }
    return "?";
}

const char* testName(Test test) {
    switch (test) {
    case Test::Set: return "set";
    case Test::Clear: return "clear";
    case Test::Equal: return "equal";
    case Test::NotEqual: return "notEqual";
    case Test::Less: return "less";
    case Test::Greater: return "greater";
    }
    return "?";
}

std::optional<Test> testFromName(std::string_view name) {
    if (name == "set") return Test::Set;
    if (name == "clear") return Test::Clear;
    if (name == "equal") return Test::Equal;
    if (name == "notEqual") return Test::NotEqual;
    if (name == "less") return Test::Less;
    if (name == "greater") return Test::Greater;
    return std::nullopt;
}

const char* actionKindName(ActionKind kind) {
    switch (kind) {
    case ActionKind::Wait: return "wait";
    case ActionKind::Move: return "move";
    case ActionKind::Face: return "face";
    case ActionKind::Pose: return "pose";
    case ActionKind::Interact: return "interact";
    case ActionKind::Equip: return "equip";
    case ActionKind::Unequip: return "unequip";
    case ActionKind::Set: return "set";
    }
    return "?";
}

std::optional<ActionKind> actionKindFromName(std::string_view name) {
    if (name == "wait") return ActionKind::Wait;
    if (name == "move" || name == "walkTo" || name == "goTo") return ActionKind::Move;
    if (name == "face" || name == "lookAt") return ActionKind::Face;
    if (name == "pose" || name == "play") return ActionKind::Pose;
    if (name == "interact") return ActionKind::Interact;
    if (name == "equip") return ActionKind::Equip;
    if (name == "unequip") return ActionKind::Unequip;
    if (name == "set") return ActionKind::Set;
    return std::nullopt;
}

const char* actionResultName(ActionResult result) {
    switch (result) {
    case ActionResult::Completed: return "completed";
    case ActionResult::Skipped: return "skipped";
    case ActionResult::Failed: return "failed";
    case ActionResult::Cancelled: return "cancelled";
    }
    return "?";
}

const char* authorityName(Authority authority) {
    switch (authority) {
    case Authority::Routine: return "routine";
    case Authority::Action: return "action";
    case Authority::Director: return "director";
    }
    return "?";
}

// ---- the navigator-backed path provider ---------------------------------------------------------

RouteStatus NavigatorPath::route(glm::vec2 from, glm::vec2 to, std::vector<glm::vec2>& out) const {
    out.clear();
    if (nav_ == nullptr || !nav_->valid()) {
        // No terrain: the world is the y = 0 plane and every straight line across it is a route.
        // The same answer `Navigator::groundHeight` gives, for the same reason.
        out.push_back(to);
        return RouteStatus::Ready;
    }
    if (!nav_->navigable(to)) {
        return RouteStatus::Unreachable;
    }
    if (const NavGrid* grid = nav_->grid(); grid != nullptr && grid->valid()) {
        std::uint16_t mine = 0;
        if (acrossDivide(from, to, &mine)) {
            // ADR-932. The nearest dry ground of its own region -- the bank -- and only when its
            // region has none, the nearest of it at all: a walker allowed to wade does not end an
            // errand it cannot finish standing in the river that stopped it.
            const float cell = grid->cellSize();
            glm::vec2 near(0.0f);
            bool dry = grid->nearestInRegion(to, mine, near, true);
            if (!dry && !grid->nearestInRegion(to, mine, near, false)) {
                return RouteStatus::Unreachable; // a region with no cells: no nearer point exists
            }
            out.push_back(edgeToward(*nav_, near, to, cell, dry));
            return RouteStatus::Nearest;
        }
        // ADR-936: one region, and water it cannot wade across the straight line. The planner's
        // route round, when it has one that bends; its default price on wading, so a ford the planner
        // would take is taken and a channel it would walk round is walked round. Anything else --
        // no route inside the search budget, an end it cannot place, a route that is the straight
        // line after all -- keeps the straight line, which is what every walk did before.
        if (crossesDeepWater(from, to)) {
            PathRequest request;
            request.from = from;
            request.to = to;
            const PathResult round = nav_->requestPath(request);
            if (round.status == PathStatus::Ok && round.waypoints.size() > 1) {
                out = round.waypoints;
                out.back() = to; // the planner snaps its end to a cell; `to` is standable (above)
                return RouteStatus::Ready;
            }
        }
    }
    out.push_back(to);
    return RouteStatus::Ready;
}

bool NavigatorPath::acrossDivide(glm::vec2 from, glm::vec2 to, std::uint16_t* mine) const {
    // ADR-932: a goal on ground not connected to the walker's is not a straight line into the water.
    // Placed in regions the way the planner places a start (3 cells) and a goal (4 cells), so this
    // and `NavGrid::path`'s `Unreachable` are one statement. An end the graph cannot place -- a body
    // standing far off the walkable set, which ADR-908's refuge walk brings back -- is not a claim
    // about regions, and keeps the straight line.
    const NavGrid* grid = nav_ != nullptr ? nav_->grid() : nullptr;
    if (grid == nullptr || !grid->valid()) {
        return false;
    }
    const float cell = grid->cellSize();
    const std::uint16_t here = grid->regionNear(from, cell * 3.0f);
    const std::uint16_t there = grid->regionNear(to, cell * 4.0f);
    if (mine != nullptr) {
        *mine = here;
    }
    return here != 0 && there != 0 && here != there;
}

bool NavigatorPath::reaches(glm::vec2 from, glm::vec2 to) const {
    // ADR-936: `route`'s own two refusals, without the route -- so a place a considerer offers is a
    // place the walk it pushes can end at, by the same test the walk will make.
    if (nav_ == nullptr || !nav_->valid()) {
        return true;
    }
    return nav_->navigable(to) && !acrossDivide(from, to);
}

bool NavigatorPath::crossesDeepWater(glm::vec2 from, glm::vec2 to) const {
    if (nav_ == nullptr || !nav_->valid()) {
        return false;
    }
    // Every metre of the line, both ends included, against the world's own rule for this walker:
    // `Submerged` is water deeper than its wade band (or, for a walker that does not wade, water at
    // all). Its depth is read as well because the terrain's rules fire slope first, and a steep
    // bank under the water is still water to a body walking into it. A metre, because the grid's
    // four-metre cells can hold a channel between two dry centres, and a body is about a metre wide.
    const float wade = nav_->settings().wadeDepth;
    const float length = glm::length(to - from);
    const int steps = std::max(1, static_cast<int>(std::ceil(length)));
    for (int i = 0; i <= steps; ++i) {
        const glm::vec2 p = from + (to - from) * (static_cast<float>(i) / static_cast<float>(steps));
        const NavSample s = nav_->sample(p);
        if (s.reject == NavReject::Submerged || (wade > 0.0f && s.waterDepth > wade)) {
            return true;
        }
    }
    return false;
}

glm::vec2 NavigatorPath::steer(glm::vec2 from, glm::vec2 to, float lookahead) const {
    if (nav_ == nullptr || !nav_->valid()) {
        const glm::vec2 d = to - from;
        const float length = glm::length(d);
        return length > 1e-5f ? d / length : glm::vec2(0.0f);
    }
    return nav_->steer(from, to, lookahead);
}

float NavigatorPath::groundHeight(glm::vec2 p) const {
    return nav_ == nullptr ? 0.0f : nav_->groundHeight(p);
}

bool NavigatorPath::clear(glm::vec2 from, glm::vec2 to) const {
    return nav_ == nullptr || !nav_->valid() || nav_->pathClear(from, to);
}

bool NavigatorPath::walkable(glm::vec2 p) const {
    return nav_ == nullptr || !nav_->valid() || nav_->navigable(p);
}

bool NavigatorPath::refuge(glm::vec2 from, glm::vec2& out) const {
    return nav_ != nullptr && nav_->valid() && nav_->refuge(from, out);
}

// ---- the queue ---------------------------------------------------------------------------------

void ActionQueue::push(ActionDesc action, Authority authority) {
    std::vector<ActionDesc> one;
    one.push_back(std::move(action));
    push(std::move(one), authority);
}

void ActionQueue::push(std::vector<ActionDesc> actions, Authority authority) {
    const auto t = static_cast<std::size_t>(authority);
    Layer& layer = layers_[t];
    // A push onto an empty or drained tier starts a new list (Phase D §19); a push onto a running
    // one extends the list it is running, and keeps its serial.
    if (layer.index >= layer.actions.size()) {
        layer.serial = ++serials_[t];
        layer.anyFailed = false;
        layer.failReason.clear();
    }
    layer.actions.insert(layer.actions.end(), std::make_move_iterator(actions.begin()),
                         std::make_move_iterator(actions.end()));
}

void ActionQueue::override(std::vector<ActionDesc> actions, Authority authority, double now) {
    cancel(authority, now);
    const auto t = static_cast<std::size_t>(authority);
    Layer& layer = layers_[t];
    layer.actions = std::move(actions);
    layer.index = 0;
    layer.started = false;
    layer.elapsed = 0.0;
    layer.progress = Progress{};
    layer.serial = ++serials_[t];
    layer.anyFailed = false;
    layer.failReason.clear();
}

void ActionQueue::cancel(Authority authority, double now) {
    Layer& layer = layers_[static_cast<std::size_t>(authority)];
    if (layer.started && layer.index < layer.actions.size()) {
        ActionEvent event;
        event.entity = owner_;
        event.action = layer.actions[layer.index].name.empty()
                           ? actionKindName(layer.actions[layer.index].kind)
                           : layer.actions[layer.index].name;
        event.result = ActionResult::Cancelled;
        event.time = now;
        if (listener_) {
            listener_(event);
        }
        if (sink_ != nullptr) {
            sink_->push_back(std::move(event));
        }
    }
    layer = Layer{};
}

void ActionQueue::clear(double now) {
    for (std::size_t i = 0; i < kAuthorityCount; ++i) {
        cancel(static_cast<Authority>(i), now);
    }
    driver_ = -1;
}

void ActionQueue::hold(Authority authority, bool held) {
    layers_[static_cast<std::size_t>(authority)].heldFlag = held;
}

bool ActionQueue::held(Authority authority) const {
    return layers_[static_cast<std::size_t>(authority)].heldFlag;
}

int ActionQueue::topLayer() const {
    for (int i = static_cast<int>(kAuthorityCount) - 1; i >= 0; --i) {
        if (layers_[static_cast<std::size_t>(i)].live()) {
            return i;
        }
    }
    return -1;
}

bool ActionQueue::running() const { return topLayer() >= 0; }

Authority ActionQueue::authority() const {
    const int top = topLayer();
    return top < 0 ? Authority::Routine : static_cast<Authority>(top);
}

const ActionDesc* ActionQueue::current() const {
    const int top = topLayer();
    return top < 0 ? nullptr : current(static_cast<Authority>(top));
}

const ActionDesc* ActionQueue::current(Authority authority) const {
    const Layer& layer = layers_[static_cast<std::size_t>(authority)];
    return layer.index < layer.actions.size() ? &layer.actions[layer.index] : nullptr;
}

std::span<const glm::vec2> ActionQueue::route() const {
    const int top = topLayer();
    if (top < 0) {
        return {};
    }
    const Layer& layer = layers_[static_cast<std::size_t>(top)];
    const ActionDesc* action = current(static_cast<Authority>(top));
    if (action == nullptr || action->kind != ActionKind::Move || !layer.progress.routed) {
        return {};
    }
    return layer.progress.waypoints;
}

std::size_t ActionQueue::routeLeg() const {
    const int top = topLayer();
    return top < 0 ? 0 : layers_[static_cast<std::size_t>(top)].progress.waypoint;
}

ActionQueue::Standing ActionQueue::standing(Authority authority) const {
    const Layer& layer = layers_[static_cast<std::size_t>(authority)];
    Standing out;
    out.serial = layer.serial;
    out.failed = layer.anyFailed;
    out.reason = layer.failReason;
    const ActionDesc* action = current(authority);
    out.moving = action != nullptr && action->kind == ActionKind::Move && layer.started;
    out.stalledSeconds = out.moving ? layer.progress.sinceProgress : 0.0;
    return out;
}

double ActionQueue::elapsed() const {
    const int top = topLayer();
    return top < 0 ? 0.0 : layers_[static_cast<std::size_t>(top)].elapsed;
}

double ActionQueue::elapsed(Authority authority) const {
    return layers_[static_cast<std::size_t>(authority)].elapsed;
}

std::size_t ActionQueue::pending() const {
    std::size_t total = 0;
    for (std::size_t i = 0; i < kAuthorityCount; ++i) {
        total += pending(static_cast<Authority>(i));
    }
    return total;
}

std::size_t ActionQueue::pending(Authority authority) const {
    const Layer& layer = layers_[static_cast<std::size_t>(authority)];
    return layer.index < layer.actions.size() ? layer.actions.size() - layer.index : 0;
}

void ActionQueue::reset() {
    for (Layer& layer : layers_) {
        layer = Layer{};
    }
    for (std::size_t t = 0; t < kAuthorityCount; ++t) {
        serials_[t] = 0;
        drained_[t] = Drained{};
    }
    driver_ = -1;
}

std::size_t ActionQueue::labelIndex(const Layer& layer, const std::string& label) const {
    for (std::size_t i = 0; i < layer.actions.size(); ++i) {
        if (layer.actions[i].name == label) {
            return i;
        }
    }
    return layer.actions.size();
}

void ActionQueue::emit(const ActionContext& ctx, const ActionDesc& action, ActionResult result,
                       const std::string& reason) {
    ActionEvent event;
    event.entity = ctx.self != nullptr ? ctx.self->name() : std::string{};
    event.action = action.name.empty() ? actionKindName(action.kind) : action.name;
    event.event = action.onComplete;
    if (action.kind == ActionKind::Interact) {
        event.interaction = action.target.name + "." + action.target.member;
    }
    event.result = result;
    event.reason = reason;
    event.time = ctx.time;
    if (listener_) {
        listener_(event);
    }
    if (ctx.events != nullptr) {
        ctx.events->push_back(std::move(event));
    }
}

namespace {

// Where a target is, in world space. False when it cannot be resolved *now* -- which is not the
// same as never: an entity that has not been placed yet resolves later, so a caller retries rather
// than failing the action outright.
bool resolvePoint(const ActionContext& ctx, const ActionTarget& target, glm::vec3& out) {
    switch (target.kind) {
    case TargetKind::None:
        return false;
    case TargetKind::Point:
        out = target.point;
        return true;
    case TargetKind::EntityRef:
    case TargetKind::Node:
    case TargetKind::Interaction: {
        if (ctx.world == nullptr) {
            return false;
        }
        // A socket on the target, when one was named and the target has it: that is the brief's
        // "a socket on a prop" -- the place to stand to sit down, the place the item hangs.
        if (!target.member.empty() && target.kind != TargetKind::Interaction) {
            if (const Entity* other = ctx.world->find(target.name)) {
                scene::Transform t;
                if (resolved(other->socketTransform(target.member, t))) {
                    out = t.position;
                    return true;
                }
            }
        }
        if (target.kind == TargetKind::Interaction) {
            if (const Entity* other = ctx.world->find(target.name)) {
                if (const InteractionDesc* verb = other->interaction(target.member)) {
                    scene::Transform t;
                    if (!verb->socket.empty() && resolved(other->socketTransform(verb->socket, t))) {
                        out = t.position;
                        return true;
                    }
                }
            }
        }
        return ctx.world->pointOfInterest(target.name, out);
    }
    }
    return false;
}

Entity* findEntity(const ActionContext& ctx, const std::string& name) {
    if (ctx.world == nullptr) {
        return nullptr;
    }
    if (name.empty()) {
        return ctx.self;
    }
    return ctx.world->find(name);
}

bool testProperty(Test test, float value, float against, bool declared) {
    switch (test) {
    case Test::Set: return declared && value > 0.5f;
    case Test::Clear: return !declared || value <= 0.5f;
    case Test::Equal: return declared && std::abs(value - against) < 1e-4f;
    case Test::NotEqual: return !declared || std::abs(value - against) >= 1e-4f;
    case Test::Less: return declared && value < against;
    case Test::Greater: return declared && value > against;
    }
    return false;
}

bool conditionsMet(const ActionContext& ctx, const std::vector<Condition>& conditions,
                   const Entity* defaultSubject) {
    for (const Condition& condition : conditions) {
        const Entity* subject = condition.on.empty() ? defaultSubject
                                                     : (ctx.world != nullptr ? ctx.world->find(condition.on) : nullptr);
        const bool declared = subject != nullptr && subject->hasProperty(condition.property);
        const float value = declared ? subject->property(condition.property) : 0.0f;
        if (!testProperty(condition.test, value, condition.value, declared)) {
            return false;
        }
    }
    return true;
}

void applySets(const ActionContext& ctx, const std::vector<PropertySet>& sets, Entity* defaultSubject) {
    for (const PropertySet& set : sets) {
        Entity* subject = set.on.empty() ? defaultSubject : findEntity(ctx, set.on);
        if (subject != nullptr) {
            subject->setProperty(set.property, set.value);
        }
    }
}

} // namespace

void ActionQueue::begin(Layer& layer, const ActionContext& ctx, EntityState& state) {
    layer.started = true;
    layer.elapsed = 0.0;
    layer.progress = Progress{};
    const ActionDesc& action = layer.actions[layer.index];
    // ADR-908: a walk-through mover starts a walk at the pace the body already has. The old mover
    // started every `move` from rest, which was harmless for it -- it pivoted before it went anyway
    // -- and is the whole difference for one that turns on a circle: a decider that changes its
    // mind mid-walk would otherwise stop the body dead, count it as "at rest", and pivot. Only
    // where a turn radius is authored, so the old mover is the old mover exactly.
    if (action.kind == ActionKind::Move && ctx.gait != nullptr && ctx.gait->turnRadius > 0.0f) {
        layer.progress.speed = std::max(0.0f, state.speed);
    }
    if (action.kind == ActionKind::Interact && ctx.world != nullptr) {
        Entity* prop = ctx.world->find(action.target.name);
        if (prop != nullptr && ctx.self != nullptr) {
            if (const InteractionDesc* verb = prop->interaction(action.target.member)) {
                if (verb->exclusive) {
                    layer.progress.claimed = prop->claim(action.target.member, ctx.self->name());
                }
            }
        }
    }
}

void ActionQueue::release(Layer& layer, const ActionContext& ctx) {
    if (!layer.progress.claimed || ctx.world == nullptr || ctx.self == nullptr) {
        return;
    }
    const ActionDesc& action = layer.actions[layer.index];
    if (Entity* prop = ctx.world->find(action.target.name)) {
        prop->release(action.target.member, ctx.self->name());
    }
    layer.progress.claimed = false;
}

void ActionQueue::finish(Layer& layer, const ActionContext& ctx, ActionResult result, std::string reason) {
    const ActionDesc& action = layer.actions[layer.index];
    release(layer, ctx);
    if (result == ActionResult::Completed) {
        applySets(ctx, action.set, ctx.self);
    }
    emit(ctx, action, result, reason);

    // The branch. A skipped action may say where to carry on from; everything else simply moves to
    // the next. A label that names nothing is a jump nobody can follow, so it falls through to the
    // next action and says so through the world's problem list rather than silently looping.
    std::size_t next = layer.index + 1;
    if (result == ActionResult::Skipped && !action.otherwise.empty()) {
        const std::size_t target = labelIndex(layer, action.otherwise);
        if (target < layer.actions.size()) {
            next = target;
        }
    }
    if (result == ActionResult::Failed && !layer.anyFailed) {
        layer.anyFailed = true;
        layer.failReason = reason;
    }
    layer.index = next;
    layer.started = false;
    layer.elapsed = 0.0;
    layer.progress = Progress{};
    // Phase D §19: the list is over. Recorded here, where it happens, rather than inferred later
    // from `pending() == 0` -- which is also true of a tier that was never given anything.
    if (layer.index >= layer.actions.size()) {
        Drained& d = drained_[static_cast<std::size_t>(&layer - layers_)];
        d.serial = layer.serial;
        d.failed = layer.anyFailed;
        d.reason = layer.failReason;
    }
}

ActionOutput ActionQueue::update(const ActionContext& ctx, EntityState& state) {
    ActionOutput out;
    // Drained tiers are emptied at the *top* of an update rather than the moment the last action
    // finished, for two reasons that both bite. `ActionOutput::activity` is a view into the action
    // that is running, and clearing the vector under it would dangle; and a schedule pushes its
    // next entry between two updates, onto a tier whose index is already past the end -- clearing
    // then would throw away what it just pushed. Checking here, before anything is read, is the
    // one moment when neither is true.
    for (Layer& layer : layers_) {
        if (!layer.actions.empty() && layer.index >= layer.actions.size()) {
            layer.actions.clear();
            layer.index = 0;
            layer.started = false;
            layer.elapsed = 0.0;
            layer.progress = Progress{};
        }
    }
    const int top = topLayer();
    if (top != driver_) {
        // The driver changed. Whatever the *lower* tier was doing keeps its elapsed seconds and its
        // progress exactly as they are -- that is the resume ADR-091 requires -- unless the author
        // asked for a replay, in which case it is put back to the start of the same action.
        if (driver_ >= 0 && driver_ != top) {
            Layer& previous = layers_[static_cast<std::size_t>(driver_)];
            if (previous.started && previous.index < previous.actions.size() &&
                !previous.actions[previous.index].resumable) {
                release(previous, ctx);
                previous.started = false;
                previous.elapsed = 0.0;
                previous.progress = Progress{};
            }
        }
        driver_ = top;
    }
    if (top < 0) {
        return out;
    }
    Layer& layer = layers_[static_cast<std::size_t>(top)];

    // At most two actions are touched per tick. Without a bound, a list of instantaneous `set`s --
    // or a conditional branch that jumps backwards over one -- would drain, or spin, inside a
    // single frame. Bounded rather than forbidden: a queue of eight sets takes four ticks, an
    // unsatisfiable branch burns two steps a frame instead of hanging, and nothing loops forever.
    for (int step = 0; step < 2 && layer.index < layer.actions.size(); ++step) {
        const ActionDesc& action = layer.actions[layer.index];
        if (!layer.started) {
            if (!conditionsMet(ctx, action.when, ctx.self)) {
                finish(layer, ctx, ActionResult::Skipped, "conditions not met");
                continue;
            }
            begin(layer, ctx, state);
        }
        layer.elapsed += ctx.dt;

        bool done = false;
        std::string reason;
        bool failed = false;
        std::string_view activity = action.activity;
        bool movement = false;

        switch (action.kind) {
        case ActionKind::Set: {
            done = true;
            break;
        }
        case ActionKind::Wait: {
            state.speed = 0.0f;
            done = layer.elapsed >= action.duration;
            break;
        }
        case ActionKind::Pose: {
            state.speed = 0.0f;
            // ADR-300, and the half of the pose layer seam that had no writer.
            //
            // A `Pose` that names a target is a body attending to *that thing*: `interest`,
            // `investigate` and `route` all emit one as the last step of an errand, and until now
            // the target went nowhere because a pose does not move. `Explore::stepObserve` has
            // always published `lookTarget` at exactly this moment and `decide` never did, so the
            // five characters ADR-344 ported from `explore` to `decide` kept their authored aim
            // layer and lost the only thing that drove it -- measured over ninety seconds of the
            // film, four of the five had `hasLookTarget` false on every frame and turned their
            // heads exactly never.
            //
            // It is published here rather than in the decider because it is a property of the
            // action and not of what chose it: a schedule, a director or a hand-written action
            // list that says "stand here and look at that" now means it. Pose intent only --
            // `lookAt` decides whether the *body* turns, and the layer stack decides what the head
            // does (ADR-260: this writes neither a position nor a MotionOffset).
            if (action.target.kind != TargetKind::None) {
                glm::vec3 at{0.0f};
                if (resolvePoint(ctx, action.target, at)) {
                    state.lookTarget = at;
                    state.hasLookTarget = true;
                }
            }
            // A pose with no duration runs until something else ends it: a character told to sleep
            // sleeps until the director says otherwise, and inventing a length would be a lie.
            done = action.duration > 0.0 && layer.elapsed >= action.duration;
            break;
        }
        case ActionKind::Face: {
            glm::vec3 point{0.0f};
            if (!resolvePoint(ctx, action.target, point)) {
                failed = true;
                reason = "no such target";
                break;
            }
            const glm::vec2 to = flat(point) - flat(state.position());
            if (glm::length(to) > 1e-4f) {
                const float wanted = std::atan2(to.x, to.y);
                const float delta = angleDelta(state.yaw, wanted);
                // rad/s. ADR-908: the body's own authored turn rate before the verb's old default,
                // so a body an author slowed turns at that pace when it faces something too.
                const float authored =
                    ctx.gait != nullptr && ctx.gait->turnRate > 0.0f ? ctx.gait->turnRate / kDegrees : 0.0f;
                const float rate = action.speed > 0.0f ? action.speed : (authored > 0.0f ? authored : 2.5f);
                const float step2 = rate * static_cast<float>(ctx.dt);
                const float applied = std::clamp(delta, -step2, step2);
                state.yaw += applied;
                state.turnRate = applied / std::max(static_cast<float>(ctx.dt), 1e-4f);
                const float tolerance = action.tolerance > 0.0f ? action.tolerance : 0.05f;
                done = std::abs(angleDelta(state.yaw, wanted)) <= tolerance;
            } else {
                done = true;
            }
            state.speed = 0.0f;
            movement = true;
            if (!done && action.duration > 0.0 && layer.elapsed >= action.duration) {
                done = true;
            }
            break;
        }
        case ActionKind::Move: {
            glm::vec3 point{0.0f};
            if (!resolvePoint(ctx, action.target, point)) {
                failed = true;
                reason = "no such target";
                break;
            }
            const glm::vec2 goal = flat(point);
            const glm::vec2 here = flat(state.position());
            const IPathProvider* path = ctx.path;
            const float tolerance = action.tolerance > 0.0f ? action.tolerance : kMoveTolerance;
            if (!layer.progress.routed) {
                if (path == nullptr) {
                    layer.progress.waypoints.assign(1, goal);
                    layer.progress.routed = true;
                } else {
                    const RouteStatus status = path->route(here, goal, layer.progress.waypoints);
                    if (status == RouteStatus::Unreachable) {
                        failed = true;
                        reason = "unreachable";
                        break;
                    }
                    if (status == RouteStatus::Pending) {
                        state.speed = 0.0f;
                        movement = true;
                        break; // ask again next tick; a planner is allowed to take its time
                    }
                    layer.progress.routed = true;
                    layer.progress.shortOf = status == RouteStatus::Nearest && !layer.progress.waypoints.empty();
                    // ADR-936: a route round the water to a goal the body already stands within its
                    // tolerance of is not walked. Arriving within `tolerance` is what the move means,
                    // and the straight line had it arrive on this step, as it still does.
                    if (layer.progress.waypoints.size() > 1 && glm::length(goal - here) <= tolerance) {
                        layer.progress.waypoints.assign(1, goal);
                    }
                }
                layer.progress.waypoint = 0;
                layer.progress.bestDistance =
                    layer.progress.waypoints.size() > 1
                        ? routeLeft(layer.progress, here)
                        : glm::length((layer.progress.shortOf ? layer.progress.waypoints.back() : goal) - here);
                layer.progress.sinceProgress = 0.0;
            }
            // The target may move (it is an entity, not a pin), so the last waypoint always tracks
            // the goal rather than the place the goal was when the route was asked for -- unless the
            // route ends short of the goal (ADR-932), whose end is the nearest point the body can
            // reach and stays there.
            const glm::vec2 goalWas =
                layer.progress.waypoints.empty() || layer.progress.shortOf ? goal : layer.progress.waypoints.back();
            if (!layer.progress.waypoints.empty() && !layer.progress.shortOf) {
                layer.progress.waypoints.back() = goal;
            }
            const glm::vec2 end = layer.progress.shortOf ? layer.progress.waypoints.back() : goal;
            const float distance = glm::length(end - here);
            const GaitSettings gait = ctx.gait != nullptr ? *ctx.gait : GaitSettings{};
            const float wantedSpeed = action.speed > 0.0f ? action.speed : gait.walkSpeed;
            // ADR-936: on a route round (several waypoints), the walk is over on its last leg only --
            // a goal across the water can be nearer than the tolerance while the walk round has most
            // of its way to go -- and what is left of it is the route's length, not the straight
            // line's: the braking into the goal and the stuck clock both read `remaining`. On a route
            // of one waypoint, which is every route before ADR-936, `remaining` is `distance`.
            const bool lastLeg = layer.progress.waypoint + 1 >= layer.progress.waypoints.size();
            const float remaining = lastLeg ? distance : routeLeft(layer.progress, here);
            // ADR-944: arrived is within the tolerance of where the goal is now, and behind a goal
            // moving off, within the gap the braking below holds behind it (`trailingGap`).
            const float trailing =
                trailingGap(goal - goalWas, end - here, distance, wantedSpeed, gait.decel, ctx.dt);
            if (lastLeg && distance <= tolerance + trailing) {
                state.speed = 0.0f;
                movement = true;
                if (layer.progress.shortOf) {
                    // ADR-932: as near as it can get, and not where it was sent. The rest of the list
                    // still runs -- a reaction's face and look happen from the bank -- and the list is
                    // remembered as one that failed.
                    failed = true;
                    reason = kCannotReach;
                } else {
                    done = true;
                }
                break;
            }
            const glm::vec2 waypoint =
                layer.progress.waypoint < layer.progress.waypoints.size()
                    ? layer.progress.waypoints[layer.progress.waypoint]
                    : goal;
            // ADR-936: a corner on the way is passed within a leg's reach -- two turning circles, so
            // a body that walks through its turns (ADR-908) swings onto the next leg rather than
            // orbiting the corner -- and not within the goal's `tolerance`, which for a post is 15 m
            // and would cut the corner back into the water the route went round.
            const float legReach = std::max(kLegReach, (ctx.gait != nullptr ? ctx.gait->turnRadius : 0.0f) * 2.0f);
            if (glm::length(waypoint - here) <= legReach &&
                layer.progress.waypoint + 1 < layer.progress.waypoints.size()) {
                ++layer.progress.waypoint;
            }

            glm::vec2 direction = waypoint - here;
            const float toWaypoint = glm::length(direction);
            bool escaping = false; // walking back onto the walkable set before the errand (below)
            direction = toWaypoint > 1e-5f ? direction / toWaypoint : glm::vec2(0.0f);
            if (path != nullptr) {
                // ADR-908: at least a turn and a half ahead for a body that turns on a circle, so
                // it has room to walk round what the fan finds. `max` with 0 is the old lookahead.
                const float lookahead = std::max(std::max(wantedSpeed * 1.5f, 2.0f), gait.turnRadius * 1.5f);
                const glm::vec2 steered = path->steer(here, waypoint, lookahead);
                glm::vec2 refuge(0.0f);
                if (glm::length(steered) > 0.5f) {
                    direction = steered;
                } else if (path->refuge(here, refuge) && glm::length(refuge - here) > 1e-3f) {
                    // ADR-908: every way is blocked because the body is standing *off* the walkable
                    // set -- the steering fan samples from the body outward, so from there no way
                    // is ever clear (ADR-162) -- and not because the world is closed. `wander` has
                    // walked back onto the set since ADR-240; a `move` failed "blocked", and the
                    // decider's next errand failed the same way from the same spot, for ever.
                    // Measured on GV3 with walk-through turns: rook turned onto such a spot at
                    // 87.3 s and stood the other 139 s of the film, every errand "blocked". Now the
                    // move walks to the nearest refuge first, and steers on from there.
                    direction = glm::normalize(refuge - here);
                    escaping = true;
                } else {
                    failed = true;
                    reason = "blocked";
                    break;
                }
            }
            // Turn towards the heading, then travel at the fraction of full speed the facing
            // allows, then let the accel/decel model decide how much of that it may actually have.
            // The same order the wander behaviour uses, so a character driven by an action and a
            // character driven by a behaviour move identically.
            //
            // ADR-908: the rate is the body's own when it authors one. With no turn radius this is
            // the old mover to the bit -- turn at the rate, travel at the cosine of what is left --
            // and every turn over 90 degrees is a stop and a pivot. With one, the mover walks
            // through the turn on a circle of that radius and pivots only from rest (gait.hpp).
            const float wantedYaw = std::atan2(direction.x, direction.y);
            const float delta = angleDelta(state.yaw, wantedYaw);
            const float turnRate = gait.turnRate > 0.0f ? gait.turnRate / kDegrees : kMoveTurnRate;
            float alignment = 0.0f;
            float error = 0.0f;
            if (gait.turnRadius <= 0.0f) {
                const float turnStep = turnRate * static_cast<float>(ctx.dt);
                const float applied = std::clamp(delta, -turnStep, turnStep);
                state.yaw += applied;
                state.turnRate = applied / std::max(static_cast<float>(ctx.dt), 1e-4f);
                alignment = std::max(0.0f, std::cos(angleDelta(state.yaw, wantedYaw)));
            } else {
                // The pace first, from the error it has; the turn after, once the pace is known
                // (gait.hpp). A target inside the circle it turns on cannot be walked to -- it would
                // orbit it -- so it brakes, and at rest `turnCap` lets it pivot onto the target.
                // The errand's target is the point of the errand, so unlike a wander's it is not
                // counted as reached.
                const TurnSettings turning{turnRate, gait.turnRadius};
                const float pace = layer.progress.speed;
                error = delta;
                alignment = insideTurn(turning, pace, toWaypoint, error) ? 0.0f : turnPace(turning, pace, error);
                // The fan checked the way it offers, and a body walking through its turn travels
                // along its *heading*, which is not that way until the turn is done. Where the heading
                // is not clear for as far as the body needs to stop, the turn cannot be walked: it
                // brakes, and at rest pivots onto the checked way (`turnCap`). This is how rook came
                // to stand off the walkable set above -- a 1.5 m circle, walked at half pace, into
                // ground the fan never looked at. Asked only of a body standing on the walkable set:
                // it is there to keep a body from leaving it, and from off it every line fails, so a
                // body walking back on would brake at the edge instead of stepping over it.
                if (alignment > 0.0f && path != nullptr && std::abs(error) > kHeadingCheck && path->walkable(here)) {
                    const glm::vec2 heading(std::sin(state.yaw), std::cos(state.yaw));
                    const float stopping = pace * pace / (2.0f * std::max(gait.decel, 0.1f));
                    if (!path->clear(here, here + heading * std::max(1.0f, stopping + 0.5f))) {
                        alignment = 0.0f;
                    }
                }
            }
            // Slow into the goal rather than stopping dead on it: v = sqrt(2 a d) is the fastest
            // speed from which the remaining distance is still enough to decelerate in.
            const float arrival = std::sqrt(std::max(0.0f, 2.0f * gait.decel * std::max(0.0f, remaining - tolerance)));
            float desired = std::min({wantedSpeed * alignment, arrival, wantedSpeed});
            // Phase D §14 "arrive": a slowing radius, when the action asks for one. The line above
            // is the fastest speed from which the body can still stop -- a braking limit, reached
            // at the last possible moment, which reads as a walk that hits a wall. This is Reynolds'
            // arrive: speed proportional to the distance left inside `arrival`, so a character
            // approaching something it means to look at visibly slows into it. Floored at a fifth
            // of the pace so the last centimetres are covered rather than approached forever.
            if (action.arrival > 0.0f) {
                const float left = std::max(0.0f, remaining - tolerance);
                desired = std::min(desired, wantedSpeed * std::clamp(left / action.arrival, 0.2f, 1.0f));
            }
            const float paceBefore = layer.progress.speed;
            layer.progress.speed =
                Gait::approach(layer.progress.speed, desired, gait.accel, gait.decel, ctx.dt);
            if (gait.turnRadius > 0.0f) {
                const TurnSettings turning{turnRate, gait.turnRadius};
                const float turnStep =
                    turnCap(turning, paceBefore, layer.progress.speed) * static_cast<float>(ctx.dt);
                const float applied = std::clamp(delta, -turnStep, turnStep);
                state.yaw += applied;
                state.turnRate = applied / std::max(static_cast<float>(ctx.dt), 1e-4f);
                error = angleDelta(state.yaw, wantedYaw);
            }
            const float travel =
                std::min(layer.progress.speed, remaining / std::max(static_cast<float>(ctx.dt), 1e-4f));
            const glm::vec2 heading(std::sin(state.yaw), std::cos(state.yaw));
            state.travel.x += heading.x * travel * static_cast<float>(ctx.dt);
            state.travel.z += heading.y * travel * static_cast<float>(ctx.dt);
            state.speed = travel;
            // Phase D §3/§15: the vector intent, published by the mover that knows it (ADR-615
            // recorded `CharacterIntent` as having no producer). The velocity the step commanded,
            // the facing it turned toward, and where it is going -- the HOW half of the intent.
            // The WHAT half (`type`) is the decider's and is written after this, by it.
            //
            // Equal by construction to the polar reconstruction `Entity::advanceMotion` would
            // otherwise make (`heading * speed`, and `speed` is `travel`), so publishing it
            // changes no MotionRequest; what it adds is that the request now *comes from* the
            // intent, and a mover that wants to strafe has a field that means it.
            state.intent.desiredVelocity = glm::vec3(heading.x, 0.0f, heading.y) * travel;
            state.intent.facing = glm::vec3(heading.x, 0.0f, heading.y);
            state.intent.hasFacing = true;
            state.intent.targetPosition = point;
            state.intent.hasTarget = true;
            state.intent.stoppingDistance = tolerance;
            state.intent.valid = true;
            if (path != nullptr) {
                const glm::vec3 p = state.position();
                state.travel.y = path->groundHeight(glm::vec2(p.x, p.z)) - state.anchor.y;
            }
            movement = true;

            // Stuck detection. Not a timeout -- a long walk is not a stuck walk -- but a lack of
            // *progress*: a character that has not got closer to its goal for `kStuckSeconds`
            // gives up with a reason, which is the difference between a bug report and a mystery.
            constexpr double kStuckSeconds = 4.0;
            // ADR-936: along the route -- a walk round the water heads away from the goal for a while
            // and is getting somewhere all the time. `remaining` is `distance` on a one-waypoint route.
            if (remaining < layer.progress.bestDistance - 0.05f) {
                layer.progress.bestDistance = remaining;
                layer.progress.sinceProgress = 0.0;
            } else if (std::abs(error) > 0.5f * kPi || escaping) {
                // ADR-908: walking round a turn is not being stuck, and neither is walking back onto
                // the walkable set, which may lead away from the goal first. A body turning back on a circle
                // walks away from its goal before it walks toward it -- half a lap of radius R --
                // and the clock waits until it is facing within 90 degrees of the way. `error` is 0
                // for the old mover, which never walks away from its goal to turn.
            } else {
                layer.progress.sinceProgress += ctx.dt;
                if (layer.progress.sinceProgress >= kStuckSeconds) {
                    failed = true;
                    reason = "stuck";
                }
            }
            if (!done && !failed && action.duration > 0.0 && layer.elapsed >= action.duration) {
                failed = true;
                reason = "out of time";
            }
            break;
        }
        case ActionKind::Interact: {
            Entity* prop = ctx.world != nullptr ? ctx.world->find(action.target.name) : nullptr;
            if (prop == nullptr) {
                failed = true;
                reason = "no such prop";
                break;
            }
            const InteractionDesc* verb = prop->interaction(action.target.member);
            if (verb == nullptr) {
                failed = true;
                reason = "prop offers no such interaction";
                break;
            }
            if (verb->exclusive && !layer.progress.claimed) {
                failed = true;
                reason = "in use";
                break;
            }
            if (!conditionsMet(ctx, verb->conditions, prop)) {
                failed = true;
                reason = "interaction conditions not met";
                break;
            }
            // Phase D §18: capability + affordance = valid interaction, checked at execution too.
            if (ctx.self != nullptr && !ctx.self->can(verb->required)) {
                failed = true;
                reason = "missing capability";
                break;
            }
            glm::vec3 point{0.0f};
            if (resolvePoint(ctx, action.target, point)) {
                // Phase D §17: a body using something is looking at it -- the same pose intent a
                // targeted `Pose` publishes (ADR-300), so an inspect reads as attention on the
                // thing rather than a stare past it.
                state.lookTarget = point;
                state.hasLookTarget = true;
                const float distance = glm::length(flat(point) - flat(state.position()));
                if (distance > verb->range) {
                    // Getting there is a `move`, written by whoever wrote the sequence. An
                    // interaction that walked to its own target would be two systems in one and
                    // would make "why did my character walk off" unanswerable.
                    failed = true;
                    reason = "out of range";
                    break;
                }
            }
            state.speed = 0.0f;
            if (activity.empty()) {
                activity = verb->activity;
            }
            const double duration = action.duration > 0.0 ? action.duration : verb->duration;
            done = duration <= 0.0 ? false : layer.elapsed >= duration;
            if (done) {
                applySets(ctx, verb->set, prop);
                if (!verb->onComplete.empty()) {
                    ActionDesc synthetic;
                    synthetic.kind = ActionKind::Interact;
                    synthetic.name = verb->name;
                    synthetic.onComplete = verb->onComplete;
                    emit(ctx, synthetic, ActionResult::Completed, {});
                }
            }
            break;
        }
        case ActionKind::Equip: {
            Entity* self = ctx.self;
            if (self == nullptr || action.target.name.empty()) {
                failed = true;
                reason = "nothing to equip";
                break;
            }
            const std::string& socket = !action.socket.empty() ? action.socket : action.target.member;
            if (!self->attach(action.target.name, socket)) {
                failed = true;
                reason = "no socket '" + socket + "'";
                break;
            }
            done = action.duration <= 0.0 || layer.elapsed >= action.duration;
            break;
        }
        case ActionKind::Unequip: {
            Entity* self = ctx.self;
            if (self == nullptr || !self->detach(action.target.name)) {
                failed = true;
                reason = "not carrying '" + action.target.name + "'";
                break;
            }
            done = action.duration <= 0.0 || layer.elapsed >= action.duration;
            break;
        }
        }

        out.driving = true;
        out.movement = movement;
        out.activity = activity;
        state.driven = true;

        if (failed) {
            finish(layer, ctx, ActionResult::Failed, std::move(reason));
            // A failure does not fall through to the next action in the same tick: the entity
            // stands still for one update and the reader sees the failure before whatever follows.
            out.activity = {};
            break;
        }
        if (!done) {
            break;
        }
        finish(layer, ctx, ActionResult::Completed, {});
        if (layer.index >= layer.actions.size()) {
            break;
        }
    }
    return out;
}

// ---- the schedule --------------------------------------------------------------------------------

void Schedule::setDesc(ScheduleDesc desc) {
    desc_ = std::move(desc);
    std::stable_sort(desc_.entries.begin(), desc_.entries.end(),
                     [](const ScheduleEntry& a, const ScheduleEntry& b) { return a.time < b.time; });
    reset();
}

void Schedule::start(double now) {
    running_ = true;
    paused_ = false;
    start_ = now;
    pausedFor_ = 0.0;
    pausedAt_ = 0.0;
    next_ = 0;
    cycle_ = 0;
}

void Schedule::stop() {
    running_ = false;
    paused_ = false;
    next_ = 0;
}

void Schedule::pause(double now, ActionQueue& queue) {
    if (!running_ || paused_) {
        return;
    }
    paused_ = true;
    pausedAt_ = now;
    // Freezing the tier rather than cancelling it is the whole difference between pause and stop:
    // the action it was in the middle of keeps its elapsed seconds, and the tier below -- the
    // entity's own behaviours -- takes over while the routine is out of the way.
    queue.hold(Authority::Routine, true);
}

void Schedule::resume(double now, ActionQueue& queue) {
    if (!running_ || !paused_) {
        return;
    }
    paused_ = false;
    pausedFor_ += now - pausedAt_;
    queue.hold(Authority::Routine, false);
}

double Schedule::localTime(double now) const {
    if (!running_) {
        return 0.0;
    }
    const double stopped = paused_ ? now - pausedAt_ : 0.0;
    return now - start_ - pausedFor_ - stopped;
}

void Schedule::update(double now, ActionQueue& queue) {
    if (!running_ || paused_ || desc_.entries.empty()) {
        return;
    }
    const double local = localTime(now);
    while (next_ < desc_.entries.size() && desc_.entries[next_].time <= local) {
        queue.push(desc_.entries[next_].actions, Authority::Routine);
        ++next_;
    }
    if (next_ >= desc_.entries.size() && desc_.loop) {
        const double period =
            desc_.period > 0.0 ? desc_.period : desc_.entries.back().time + 1.0;
        // Advance the origin by exactly one period rather than to `now`, so a loop stays on its
        // grid however long a frame took and however coarsely the entity was updated.
        start_ += period;
        next_ = 0;
        ++cycle_;
    }
}

bool Schedule::trigger(std::string_view entry, ActionQueue& queue, Authority authority) {
    for (const ScheduleEntry& item : desc_.entries) {
        if (item.name == entry) {
            queue.push(item.actions, authority);
            return true;
        }
    }
    return false;
}

void Schedule::reset() {
    running_ = false;
    paused_ = false;
    start_ = 0.0;
    pausedAt_ = 0.0;
    pausedFor_ = 0.0;
    next_ = 0;
    cycle_ = 0;
}

// ---- serialisation ---------------------------------------------------------------------------

Result<ActionTarget> targetFromJson(const nlohmann::json& j) {
    ActionTarget target;
    if (j.is_string()) {
        // The shorthand: "nightstand" is an entity, "nightstand.pickUp" is one of its verbs.
        const std::string s = j.get<std::string>();
        const std::size_t dot = s.find('.');
        if (dot == std::string::npos) {
            target.kind = TargetKind::EntityRef;
            target.name = s;
        } else {
            target.kind = TargetKind::Interaction;
            target.name = s.substr(0, dot);
            target.member = s.substr(dot + 1);
        }
        return target;
    }
    if (j.is_array() && j.size() >= 3) {
        target.kind = TargetKind::Point;
        for (int i = 0; i < 3; ++i) {
            if (!j[static_cast<std::size_t>(i)].is_number()) {
                return fail("a point target must be three numbers");
            }
            target.point[i] = j[static_cast<std::size_t>(i)].get<float>();
        }
        return target;
    }
    if (!j.is_object()) {
        return fail("a target must be a string, a point or an object");
    }
    if (j.contains("interaction") && j["interaction"].is_string()) {
        const std::string s = j["interaction"].get<std::string>();
        const std::size_t dot = s.find('.');
        target.kind = TargetKind::Interaction;
        target.name = dot == std::string::npos ? s : s.substr(0, dot);
        target.member = dot == std::string::npos ? readString(j, "verb") : s.substr(dot + 1);
        if (target.member.empty()) {
            return fail("an interaction target needs a verb: \"<prop>.<verb>\"");
        }
        return target;
    }
    if (j.contains("entity") && j["entity"].is_string()) {
        target.kind = TargetKind::EntityRef;
        target.name = j["entity"].get<std::string>();
        target.member = readString(j, "socket");
        return target;
    }
    if (j.contains("node") && j["node"].is_string()) {
        target.kind = TargetKind::Node;
        target.name = j["node"].get<std::string>();
        target.member = readString(j, "socket");
        return target;
    }
    if (j.contains("point") && j["point"].is_array() && j["point"].size() >= 3) {
        target.kind = TargetKind::Point;
        for (int i = 0; i < 3; ++i) {
            target.point[i] = j["point"][static_cast<std::size_t>(i)].is_number()
                                  ? j["point"][static_cast<std::size_t>(i)].get<float>()
                                  : 0.0f;
        }
        return target;
    }
    return fail("a target object needs one of 'entity', 'node', 'point' or 'interaction'");
}

nlohmann::json targetToJson(const ActionTarget& target) {
    nlohmann::json j = nlohmann::json::object();
    switch (target.kind) {
    case TargetKind::None:
        return j;
    case TargetKind::Point:
        j["point"] = {target.point.x, target.point.y, target.point.z};
        return j;
    case TargetKind::EntityRef:
        j["entity"] = target.name;
        break;
    case TargetKind::Node:
        j["node"] = target.name;
        break;
    case TargetKind::Interaction:
        j["interaction"] = target.name + "." + target.member;
        return j;
    }
    if (!target.member.empty()) {
        j["socket"] = target.member;
    }
    return j;
}

Result<ActionDesc> actionFromJson(const nlohmann::json& j) {
    if (!j.is_object()) {
        return fail("an action must be an object");
    }
    if (!j.contains("kind") || !j["kind"].is_string()) {
        return fail("an action needs a string 'kind'");
    }
    const std::string kindName = j["kind"].get<std::string>();
    const auto kind = actionKindFromName(kindName);
    if (!kind) {
        std::string known;
        for (int i = 0; i <= static_cast<int>(ActionKind::Set); ++i) {
            if (!known.empty()) {
                known += ", ";
            }
            known += actionKindName(static_cast<ActionKind>(i));
        }
        return fail("unknown action kind '{}' (known: {})", kindName, known);
    }
    ActionDesc action;
    action.kind = *kind;
    action.name = readString(j, "name");
    action.activity = readString(j, "activity");
    action.socket = readString(j, "socket");
    action.otherwise = readString(j, "otherwise");
    action.onComplete = readString(j, "onComplete");
    action.duration = readDouble(j, "duration", 0.0);
    action.speed = readFloat(j, "speed", 0.0f);
    action.tolerance = readFloat(j, "tolerance", 0.0f);
    action.arrival = std::max(0.0f, readFloat(j, "arrival", 0.0f));
    action.resumable = readBool(j, "resumable", true);
    if (j.contains("target")) {
        auto target = targetFromJson(j["target"]);
        if (!target) {
            return fail("action '{}': {}", kindName, target.error().message);
        }
        action.target = std::move(*target);
    }
    if (j.contains("when")) {
        auto when = conditionsFromJson(j["when"]);
        if (!when) {
            return fail("action '{}': {}", kindName, when.error().message);
        }
        action.when = std::move(*when);
    }
    if (j.contains("set")) {
        auto sets = setsFromJson(j["set"]);
        if (!sets) {
            return fail("action '{}': {}", kindName, sets.error().message);
        }
        action.set = std::move(*sets);
    }
    return action;
}

nlohmann::json actionToJson(const ActionDesc& action) {
    nlohmann::json j = nlohmann::json::object();
    j["kind"] = actionKindName(action.kind);
    if (!action.name.empty()) {
        j["name"] = action.name;
    }
    if (!action.target.empty()) {
        j["target"] = targetToJson(action.target);
    }
    if (!action.activity.empty()) {
        j["activity"] = action.activity;
    }
    if (action.duration != 0.0) {
        j["duration"] = action.duration;
    }
    if (action.speed != 0.0f) {
        j["speed"] = action.speed;
    }
    if (action.tolerance != 0.0f) {
        j["tolerance"] = action.tolerance;
    }
    if (action.arrival != 0.0f) {
        j["arrival"] = action.arrival;
    }
    if (!action.socket.empty()) {
        j["socket"] = action.socket;
    }
    if (!action.when.empty()) {
        j["when"] = conditionsToJson(action.when);
    }
    if (!action.otherwise.empty()) {
        j["otherwise"] = action.otherwise;
    }
    if (!action.set.empty()) {
        j["set"] = setsToJson(action.set);
    }
    if (!action.onComplete.empty()) {
        j["onComplete"] = action.onComplete;
    }
    if (!action.resumable) {
        j["resumable"] = false;
    }
    return j;
}

Result<std::vector<ActionDesc>> actionsFromJson(const nlohmann::json& j) {
    if (!j.is_array()) {
        return fail("'actions' must be an array");
    }
    std::vector<ActionDesc> out;
    out.reserve(j.size());
    for (const auto& item : j) {
        auto action = actionFromJson(item);
        if (!action) {
            return fail("{}", action.error().message);
        }
        out.push_back(std::move(*action));
    }
    return out;
}

nlohmann::json actionsToJson(const std::vector<ActionDesc>& actions) {
    nlohmann::json j = nlohmann::json::array();
    for (const ActionDesc& action : actions) {
        j.push_back(actionToJson(action));
    }
    return j;
}

Result<InteractionDesc> interactionFromJson(const nlohmann::json& j) {
    if (!j.is_object()) {
        return fail("an interaction must be an object");
    }
    if (!j.contains("name") || !j["name"].is_string() || j["name"].get<std::string>().empty()) {
        return fail("an interaction needs a non-empty string 'name' -- the verb it offers");
    }
    InteractionDesc interaction;
    interaction.name = j["name"].get<std::string>();
    interaction.socket = readString(j, "socket");
    interaction.activity = readString(j, "activity");
    interaction.duration = readDouble(j, "duration", 1.0);
    interaction.range = readFloat(j, "range", 1.5f);
    interaction.exclusive = readBool(j, "exclusive", true);
    interaction.onComplete = readString(j, "onComplete");
    if (j.contains("requires")) {
        if (!j["requires"].is_array()) {
            return fail("interaction '{}': 'requires' must be an array of capability names",
                        interaction.name);
        }
        for (const auto& c : j["requires"]) {
            if (!c.is_string()) {
                return fail("interaction '{}': 'requires' must be an array of capability names",
                            interaction.name);
            }
            interaction.required.push_back(c.get<std::string>());
        }
    }
    if (j.contains("conditions")) {
        auto conditions = conditionsFromJson(j["conditions"]);
        if (!conditions) {
            return fail("interaction '{}': {}", interaction.name, conditions.error().message);
        }
        interaction.conditions = std::move(*conditions);
    }
    if (j.contains("set")) {
        auto sets = setsFromJson(j["set"]);
        if (!sets) {
            return fail("interaction '{}': {}", interaction.name, sets.error().message);
        }
        interaction.set = std::move(*sets);
    }
    return interaction;
}

nlohmann::json interactionToJson(const InteractionDesc& interaction) {
    nlohmann::json j = nlohmann::json::object();
    j["name"] = interaction.name;
    if (!interaction.socket.empty()) {
        j["socket"] = interaction.socket;
    }
    if (!interaction.activity.empty()) {
        j["activity"] = interaction.activity;
    }
    j["duration"] = interaction.duration;
    j["range"] = interaction.range;
    if (!interaction.exclusive) {
        j["exclusive"] = false;
    }
    if (!interaction.conditions.empty()) {
        j["conditions"] = conditionsToJson(interaction.conditions);
    }
    if (!interaction.set.empty()) {
        j["set"] = setsToJson(interaction.set);
    }
    if (!interaction.onComplete.empty()) {
        j["onComplete"] = interaction.onComplete;
    }
    if (!interaction.required.empty()) {
        j["requires"] = interaction.required;
    }
    return j;
}

Result<ScheduleDesc> scheduleFromJson(const nlohmann::json& j) {
    if (!j.is_object()) {
        return fail("a schedule must be an object");
    }
    ScheduleDesc schedule;
    schedule.name = readString(j, "name");
    schedule.loop = readBool(j, "loop", false);
    schedule.period = readDouble(j, "period", 0.0);
    if (!j.contains("entries") || !j["entries"].is_array()) {
        return fail("a schedule needs an 'entries' array");
    }
    for (const auto& item : j["entries"]) {
        if (!item.is_object()) {
            return fail("every schedule entry must be an object");
        }
        ScheduleEntry entry;
        entry.time = readDouble(item, "time", 0.0);
        entry.name = readString(item, "name");
        if (!item.contains("actions")) {
            return fail("schedule entry '{}' has no actions", entry.name);
        }
        auto actions = actionsFromJson(item["actions"]);
        if (!actions) {
            return fail("schedule entry '{}': {}", entry.name, actions.error().message);
        }
        entry.actions = std::move(*actions);
        schedule.entries.push_back(std::move(entry));
    }
    std::stable_sort(schedule.entries.begin(), schedule.entries.end(),
                     [](const ScheduleEntry& a, const ScheduleEntry& b) { return a.time < b.time; });
    return schedule;
}

nlohmann::json scheduleToJson(const ScheduleDesc& schedule) {
    nlohmann::json j = nlohmann::json::object();
    if (!schedule.name.empty()) {
        j["name"] = schedule.name;
    }
    if (schedule.loop) {
        j["loop"] = true;
    }
    if (schedule.period > 0.0) {
        j["period"] = schedule.period;
    }
    nlohmann::json entries = nlohmann::json::array();
    for (const ScheduleEntry& entry : schedule.entries) {
        nlohmann::json item = nlohmann::json::object();
        item["time"] = entry.time;
        if (!entry.name.empty()) {
            item["name"] = entry.name;
        }
        item["actions"] = actionsToJson(entry.actions);
        entries.push_back(std::move(item));
    }
    j["entries"] = std::move(entries);
    return j;
}

Result<GaitSettings> gaitFromJson(const nlohmann::json& j) {
    if (!j.is_object()) {
        return fail("'gait' must be an object");
    }
    GaitSettings gait;
    gait.walkSpeed = readFloat(j, "walkSpeed", gait.walkSpeed);
    gait.runSpeed = readFloat(j, "runSpeed", gait.runSpeed);
    gait.moveEnter = readFloat(j, "moveEnter", gait.moveEnter);
    gait.moveExit = readFloat(j, "moveExit", gait.moveExit);
    gait.runEnter = readFloat(j, "runEnter", gait.runEnter);
    gait.runExit = readFloat(j, "runExit", gait.runExit);
    gait.turnEnter = readFloat(j, "turnEnter", gait.turnEnter);
    gait.minDwell = readFloat(j, "minDwell", gait.minDwell);
    gait.accel = readFloat(j, "accel", gait.accel);
    gait.decel = readFloat(j, "decel", gait.decel);
    // ADR-620. Either key means the author asked for a ramp; neither means they inherited one.
    gait.accelAuthored = j.contains("accel") || j.contains("decel");
    gait.blend = readFloat(j, "blend", gait.blend);
    gait.firstStep = readBool(j, "firstStep", gait.firstStep);
    gait.matchRate = readBool(j, "matchRate", gait.matchRate);
    gait.rateMin = readFloat(j, "rateMin", gait.rateMin);
    gait.rateMax = readFloat(j, "rateMax", gait.rateMax);
    gait.idleRate = readFloat(j, "idleRate", gait.idleRate);
    // ADR-908: how this body turns. Degrees per second and metres, as the keys say.
    gait.turnRate = readFloat(j, "turnRate", gait.turnRate);
    gait.turnRadius = readFloat(j, "turnRadius", gait.turnRadius);
    gait.pivotRadius = readFloat(j, "pivotRadius", gait.pivotRadius);
    if (gait.turnRate < 0.0f || gait.turnRadius < 0.0f || gait.pivotRadius < 0.0f) {
        return fail("gait: 'turnRate' ({}), 'turnRadius' ({}) and 'pivotRadius' ({}) must not be negative; "
                    "0 keeps the default",
                    gait.turnRate, gait.turnRadius, gait.pivotRadius);
    }
    // An exit above an enter is not hysteresis, it is a latch that never releases. Caught here
    // rather than discovered as a character that never stops running.
    if (gait.moveExit > gait.moveEnter) {
        return fail("gait: 'moveExit' ({}) must not be above 'moveEnter' ({})", gait.moveExit,
                    gait.moveEnter);
    }
    if (gait.runExit > gait.runEnter) {
        return fail("gait: 'runExit' ({}) must not be above 'runEnter' ({})", gait.runExit, gait.runEnter);
    }
    return gait;
}

nlohmann::json gaitToJson(const GaitSettings& gait) {
    nlohmann::json j = nlohmann::json::object();
    j["walkSpeed"] = gait.walkSpeed;
    j["runSpeed"] = gait.runSpeed;
    j["moveEnter"] = gait.moveEnter;
    j["moveExit"] = gait.moveExit;
    j["runEnter"] = gait.runEnter;
    j["runExit"] = gait.runExit;
    j["turnEnter"] = gait.turnEnter;
    j["minDwell"] = gait.minDwell;
    // **Written only when authored, or a save would promote every body to authored** (ADR-620,
    // and it is ADR-618's shape inverted): writing the inherited default back out makes the next
    // load see an explicit key, and a scene would silently start ramping the first time anyone
    // saved it. The values are the defaults in that case, so dropping them round-trips identically.
    if (gait.accelAuthored) {
        j["accel"] = gait.accel;
        j["decel"] = gait.decel;
    }
    j["blend"] = gait.blend;
    if (gait.firstStep) {
        j["firstStep"] = true;
    }
    if (gait.matchRate) {
        j["matchRate"] = true;
        j["rateMin"] = gait.rateMin;
        j["rateMax"] = gait.rateMax;
        // Written only when it is not the default, so every existing scene round-trips unchanged.
        if (gait.idleRate != GaitSettings{}.idleRate) {
            j["idleRate"] = gait.idleRate;
        }
    }
    // ADR-908: written only when they are not the defaults, so every existing scene round-trips
    // unchanged -- and a turn rate of 0 stays "not authored" rather than becoming an explicit 0.
    if (gait.turnRate != GaitSettings{}.turnRate) {
        j["turnRate"] = gait.turnRate;
    }
    if (gait.turnRadius != GaitSettings{}.turnRadius) {
        j["turnRadius"] = gait.turnRadius;
    }
    if (gait.pivotRadius != GaitSettings{}.pivotRadius) {
        j["pivotRadius"] = gait.pivotRadius;
    }
    return j;
}

} // namespace avgen::entity
