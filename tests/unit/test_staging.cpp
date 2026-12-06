// The director's contracts (ADR-210): sequence, parallel, scene queries, claims, and the failure
// cases that decide whether a shot can be shipped.
//
// Every test that guards a defect class has a negative control beside it, for the reason
// `test_entity_action.cpp` states at the top of itself: this project's recurring failure is a
// feature that quietly does nothing, and a test that would pass against a stub is how that ships.
// So the ordering test has a reordered partner; the parallel test has a sequential partner that must
// take twice as long; the `FindNearest` test has a `farthest` partner that must pick the other
// animal; the claim test has an `excludeClaimed: false` partner that must pick the same one twice.
//
// The harness is deliberately terrain-free. A director that only works over a real world would be a
// director nobody could test, and every question here -- did the steps run in order, did the claim
// hold, did the parallel cues finish together -- is a question about the decision layer rather than
// about the ground.

#include "entity/entity.hpp"
#include "params/parameter_set.hpp"
#include "signals/signal_bus.hpp"
#include "stage/staging.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <functional>
#include <string>
#include <vector>

using namespace avgen;
using Catch::Approx;
using Catch::Matchers::ContainsSubstring;

namespace {

params::ParamDesc<glm::vec3> v3(std::string path, glm::vec3 def, float lo, float hi) {
    return params::ParamDesc<glm::vec3>{.path = std::move(path),
                                        .defaultValue = def,
                                        .hardMin = glm::vec3(lo),
                                        .hardMax = glm::vec3(hi)};
}

void registerNode(params::ParameterSet& params, const std::string& node) {
    params.add(v3("nodes/" + node + "/position", glm::vec3(0.0f), -1e4f, 1e4f));
    params.add(v3("nodes/" + node + "/rotation", glm::vec3(0.0f), -360.0f, 360.0f));
    params.add(v3("nodes/" + node + "/scale", glm::vec3(1.0f), 0.001f, 100.0f));
    // hardMin/hardMax spelled out. A `ParamDesc<bool>` left at its defaults has a hard range of
    // [false, false], which clamps every write to 0 -- and then a test that asserts "hidden" passes
    // against a director that did nothing at all.
    params.add(params::ParamDesc<bool>{
        .path = "nodes/" + node + "/visible", .defaultValue = true, .hardMin = false, .hardMax = true});
    params.add(params::ParamDesc<float>{
        .path = "particles/" + node + "/spawnRate", .defaultValue = 10.0f, .hardMax = 100000.0f});
}

entity::NodeBinding bindingFor(const std::string& node, glm::vec3 anchor) {
    entity::NodeBinding b;
    b.node = node;
    b.exists = true;
    b.transformPrefix = "nodes/" + node + "/";
    b.geometryPrefix = "particles/" + node + "/";
    b.anchor = anchor;
    return b;
}

entity::EntityDesc animal(std::string name, std::vector<std::string> tags = {"animal"}) {
    entity::EntityDesc d;
    d.name = std::move(name);
    d.tags = std::move(tags);
    d.clips = {{"idle", "Walk"}, {"walk", "Walk"}};
    return d;
}

stage::Value lit(float v) { return stage::literal(v); }

stage::StepDesc step(stage::StepKind kind, std::string name) {
    stage::StepDesc s;
    s.kind = kind;
    s.name = std::move(name);
    return s;
}

stage::StepDesc waitStep(std::string name, float seconds) {
    stage::StepDesc s = step(stage::StepKind::Wait, std::move(name));
    s.duration = lit(seconds);
    return s;
}

// A world of named nodes, entities driving them, and a director over the top. Ticked at a fixed
// rate, which is what makes "how long did this take" a number rather than an impression.
struct Stage {
    params::ParameterSet params;
    signals::SignalBus bus;
    entity::EntityWorld world;
    stage::Staging staging;
    double time = 0.0;
    std::uint64_t frame = 0;

    Stage(std::vector<entity::EntityDesc> entities,
          std::vector<std::pair<std::string, glm::vec3>> nodes, stage::StagingDesc desc) {
        std::vector<entity::NodeBinding> bindings;
        for (const auto& [name, anchor] : nodes) {
            registerNode(params, name);
            bindings.push_back(bindingFor(name, anchor));
        }
        world.setEntities(std::move(entities), 7u);
        world.setBindings(std::move(bindings));
        world.registerParameters(params);
        world.bind(params);
        const auto ok = staging.setDesc(std::move(desc));
        REQUIRE(ok.has_value());
        staging.registerParameters(params);
        // One tick so every entity has an anchor and a state before anything is decided.
        tick(1.0 / 60.0);
    }

    // Published on the next tick only, so a test can fire a one-frame event the way the analysis
    // layer does.
    std::string pending;
    void fire(std::string signal) { pending = std::move(signal); }

    void tick(double seconds, double hz = 60.0) {
        const double step = 1.0 / hz;
        const int steps = std::max(1, static_cast<int>(std::round(seconds * hz)));
        for (int i = 0; i < steps; ++i) {
            params.resetFinals();
            bus.clearEvents();
            if (!pending.empty()) {
                bus.setEvent(bus.declare(pending, 0.0f, 1.0f, true), true);
                pending.clear();
            }
            stage::StageContext sc;
            sc.time = time;
            sc.dt = step;
            sc.world = &world;
            sc.params = &params;
            sc.bus = &bus;
            staging.update(sc);
            entity::EntityUpdate u;
            u.time = time;
            u.dt = step;
            u.frameIndex = frame++;
            u.bus = &bus;
            u.distanceDetail = false;
            world.update(u, params);
            time += step;
        }
    }

    [[nodiscard]] glm::vec3 where(const char* name) const {
        const entity::Entity* e = world.find(name);
        return e != nullptr ? e->state().position() : glm::vec3(0.0f);
    }
    // Every step that finished, in order, as "<beat>/<step>".
    [[nodiscard]] std::vector<std::string> done() const {
        std::vector<std::string> out;
        for (const stage::StageEvent& e : staging.log()) {
            if (e.kind == stage::StageEventKind::StepDone) {
                out.push_back(e.beat + "/" + e.step);
            }
        }
        return out;
    }
    [[nodiscard]] std::vector<std::string> boundTo(const char* role) const {
        std::vector<std::string> out;
        for (const stage::StageEvent& e : staging.log()) {
            if (e.kind == stage::StageEventKind::Bound && e.role == role) {
                out.push_back(e.detail);
            }
        }
        return out;
    }
};

// A scenario of one beat and one cue: the plainest thing the machine can run.
stage::StagingDesc oneCue(std::vector<stage::StepDesc> steps, std::string actorEntity = "hero") {
    stage::ActorDesc actor;
    actor.name = "star";
    actor.body = std::move(actorEntity);

    stage::CueDesc cue;
    cue.role = "actor";
    cue.steps = std::move(steps);

    stage::BeatDesc beat;
    beat.name = "only";
    beat.cues = {std::move(cue)};

    stage::ScenarioDesc scenario;
    scenario.name = "test";
    scenario.actor = "star";
    scenario.seed = 11u;
    scenario.maxCycles = 1;
    scenario.beats = {std::move(beat)};

    stage::StagingDesc desc;
    desc.actors = {std::move(actor)};
    desc.scenarios = {std::move(scenario)};
    return desc;
}

} // namespace

// ---- behaviour execution ------------------------------------------------------------------------

TEST_CASE("a cue runs its steps in the order it was given", "[stage][director]") {
    Stage s({animal("hero", {})}, {{"hero", glm::vec3(0.0f)}},
            oneCue({waitStep("first", 0.2f), waitStep("second", 0.2f), waitStep("third", 0.2f)}));
    s.staging.start("test", s.time);
    s.tick(1.2);
    CHECK(s.done() == std::vector<std::string>{"only/first", "only/second", "only/third"});
}

TEST_CASE("a different order is a different order", "[stage][director]") {
    // The negative control. If the machine ran steps in any order but the authored one -- or ran
    // them all at once -- the test above would pass against a stub that emitted a fixed list.
    Stage s({animal("hero", {})}, {{"hero", glm::vec3(0.0f)}},
            oneCue({waitStep("third", 0.2f), waitStep("first", 0.2f), waitStep("second", 0.2f)}));
    s.staging.start("test", s.time);
    s.tick(1.2);
    CHECK(s.done() == std::vector<std::string>{"only/third", "only/first", "only/second"});
}

TEST_CASE("wait delays the step after it", "[stage][director]") {
    Stage s({animal("hero", {})}, {{"hero", glm::vec3(0.0f)}},
            oneCue({waitStep("hold", 1.0f), waitStep("after", 0.05f)}));
    s.staging.start("test", s.time);
    s.tick(0.5);
    CHECK(s.done().empty()); // still waiting
    s.tick(0.7);
    CHECK(s.done() == std::vector<std::string>{"only/hold", "only/after"});
}

TEST_CASE("parallel cues run at the same time, and a sequence does not", "[stage][director]") {
    // Two one-second steps. In one beat with two cues they take a second; in one cue they take two.
    // That difference is the whole of what `Parallel` means here, and it is across two *entities*,
    // which a per-entity action queue structurally cannot express.
    const auto build = [](bool parallel) {
        stage::StepDesc a = waitStep("a", 1.0f);
        stage::StepDesc b = waitStep("b", 1.0f);
        b.role = "other";
        stage::BeatDesc beat;
        beat.name = "only";
        if (parallel) {
            stage::CueDesc c1;
            c1.role = "actor";
            c1.steps = {a};
            stage::CueDesc c2;
            c2.role = "other";
            c2.steps = {b};
            beat.cues = {c1, c2};
        } else {
            stage::CueDesc c1;
            c1.role = "actor";
            c1.steps = {a, b};
            beat.cues = {c1};
        }
        stage::ActorDesc actor;
        actor.name = "star";
        actor.body = "hero";
        stage::ScenarioDesc sc;
        sc.name = "test";
        sc.actor = "star";
        sc.maxCycles = 1;
        sc.beats = {std::move(beat)};
        stage::StagingDesc d;
        d.actors = {std::move(actor)};
        d.scenarios = {std::move(sc)};
        return d;
    };

    Stage par({animal("hero", {}), animal("other", {})},
              {{"hero", glm::vec3(0.0f)}, {"other", glm::vec3(10.0f, 0.0f, 0.0f)}}, build(true));
    par.staging.start("test", par.time);
    par.tick(1.3);
    INFO("parallel: " << par.done().size() << " steps done");
    CHECK(par.done().size() == 2);
    CHECK_FALSE(par.staging.running("test")); // the one cycle is over

    Stage seq({animal("hero", {}), animal("other", {})},
              {{"hero", glm::vec3(0.0f)}, {"other", glm::vec3(10.0f, 0.0f, 0.0f)}}, build(false));
    seq.staging.start("test", seq.time);
    seq.tick(1.3);
    CHECK(seq.done().size() == 1); // only the first has had time
    CHECK(seq.staging.running("test"));
    seq.tick(1.1);
    CHECK(seq.done().size() == 2);
}

TEST_CASE("moveTo arrives where the shot said", "[stage][director]") {
    stage::StepDesc move = step(stage::StepKind::MoveTo, "go");
    move.point = glm::vec3(40.0f, 12.0f, -25.0f);
    move.duration = lit(2.0f);
    Stage s({animal("hero", {})}, {{"hero", glm::vec3(0.0f)}}, oneCue({move}));
    s.staging.start("test", s.time);
    s.tick(1.0);
    const glm::vec3 half = s.where("hero");
    // Eased, so half the time is not half the distance -- but it has certainly left, and it has
    // certainly not arrived. A linear tween would put it at exactly the midpoint; the point of
    // checking both ends is that "it moved" and "it eased" are different claims.
    INFO("half way: " << half.x << ", " << half.y << ", " << half.z);
    CHECK(glm::length(half) > 1.0f);
    CHECK(glm::length(half - glm::vec3(40.0f, 12.0f, -25.0f)) > 1.0f);
    s.tick(1.2);
    const glm::vec3 there = s.where("hero");
    INFO("arrived: " << there.x << ", " << there.y << ", " << there.z);
    CHECK(glm::length(there - glm::vec3(40.0f, 12.0f, -25.0f)) < 0.01f);
    CHECK(s.done() == std::vector<std::string>{"only/go"});
}

TEST_CASE("moveTo does not arrive when it is not given the time", "[stage][director]") {
    // The negative control for the one above: the same step with ten times the distance and the
    // same two seconds must still be travelling, not teleported to the goal.
    stage::StepDesc move = step(stage::StepKind::MoveTo, "go");
    move.point = glm::vec3(400.0f, 0.0f, 0.0f);
    move.speed = lit(20.0f); // 20 s of travel
    Stage s({animal("hero", {})}, {{"hero", glm::vec3(0.0f)}}, oneCue({move}));
    s.staging.start("test", s.time);
    s.tick(2.0);
    CHECK(s.done().empty());
    CHECK(s.where("hero").x < 300.0f);
}

TEST_CASE("an actor's parts move with its body without a second transform system",
          "[stage][director][actor]") {
    // The beam is a *scene child* of the craft. The director moves the craft; nothing anywhere tells
    // the beam where to go, and it arrives anyway. This asserts the thing that would break if the
    // director had grown its own parenting: the part's own entity is untouched, and the composition
    // is what carries it.
    stage::StepDesc move = step(stage::StepKind::MoveTo, "go");
    move.point = glm::vec3(60.0f, 30.0f, 0.0f);
    move.duration = lit(1.0f);

    stage::ActorDesc actor;
    actor.name = "star";
    actor.body = "craft";
    actor.parts = {{"beam", "craft-beam"}};

    stage::CueDesc cue;
    cue.role = "actor";
    cue.steps = {move};
    stage::BeatDesc beat;
    beat.name = "only";
    beat.cues = {cue};
    stage::ScenarioDesc sc;
    sc.name = "test";
    sc.actor = "star";
    sc.maxCycles = 1;
    sc.beats = {beat};
    stage::StagingDesc d;
    d.actors = {actor};
    d.scenarios = {sc};

    Stage s({animal("craft", {}), animal("craft-beam", {})},
            {{"craft", glm::vec3(0.0f)}, {"craft-beam", glm::vec3(0.0f)}}, std::move(d));
    s.staging.start("test", s.time);
    s.tick(1.3);
    CHECK(glm::length(s.where("craft") - glm::vec3(60.0f, 30.0f, 0.0f)) < 0.01f);
    // The part's *entity* was never driven -- it has no director motion and no travel of its own.
    // Which is the point: the transform relationship is the scene's, not the director's.
    const entity::Entity* beamEntity = s.world.find("craft-beam");
    REQUIRE(beamEntity != nullptr);
    CHECK_FALSE(beamEntity->directorMotion().active);
    CHECK(glm::length(beamEntity->state().travel) < 1e-5f);
    // And the role was bound to the actor's body while the shot was running. (A finished scenario
    // drops its bindings, which is why this is checked against the log rather than against the live
    // binding.)
    bool sawActor = false;
    for (const stage::StageEvent& e : s.staging.log()) {
        sawActor = sawActor || (e.kind == stage::StageEventKind::StepDone && e.role == "actor");
    }
    CHECK(sawActor);
}

TEST_CASE("a play step asks for an activity, never a clip", "[stage][director][animation]") {
    // The indirection ADR-096 insists on. The step says "walk"; what actually plays is whatever
    // `EntityDesc::clips` maps that onto, which for the farm animals is the one clip they shipped.
    stage::StepDesc play = step(stage::StepKind::Play, "go");
    play.activity = "walk";
    play.duration = lit(0.5f);
    entity::EntityDesc hero = animal("hero", {});
    hero.clips = {{"walk", "Gallop"}, {"idle", "Standing"}};
    Stage s({hero}, {{"hero", glm::vec3(0.0f)}}, oneCue({play}));
    s.staging.start("test", s.time);
    s.tick(0.2);
    const entity::Entity* e = s.world.find("hero");
    REQUIRE(e != nullptr);
    const entity::ActionDesc* current = e->actions().current(entity::Authority::Director);
    REQUIRE(current != nullptr);
    CHECK(current->kind == entity::ActionKind::Pose);
    CHECK(current->activity == "walk"); // the activity, not "Gallop"
    CHECK(e->clipFor("walk") == "Gallop");
}

TEST_CASE("show, hide and set write the parameters an author can see", "[stage][director]") {
    stage::StepDesc hide = step(stage::StepKind::Hide, "off");
    stage::StepDesc set = step(stage::StepKind::Set, "ramp");
    set.target = "spawnRate";
    set.to = lit(500.0f);
    set.duration = lit(1.0f);
    Stage s({animal("hero", {})}, {{"hero", glm::vec3(0.0f)}}, oneCue({hide, set}));
    s.staging.start("test", s.time);
    const params::IParameter* visible = s.params.find("nodes/hero/visible");
    REQUIRE(visible != nullptr);
    // Visible before the step runs, so "hidden afterwards" is a change rather than a coincidence.
    REQUIRE(visible->baseComponent(0) == Approx(1.0f));
    s.tick(0.1);
    CHECK(visible->baseComponent(0) == Approx(0.0f));
    s.tick(0.5);
    const params::IParameter* rate = s.params.find("particles/hero/spawnRate");
    REQUIRE(rate != nullptr);
    INFO("half way through the ramp: " << rate->baseComponent(0));
    CHECK(rate->baseComponent(0) > 100.0f);
    CHECK(rate->baseComponent(0) < 450.0f);
    s.tick(0.7);
    CHECK(rate->baseComponent(0) == Approx(500.0f));
    // And reset puts the scene back exactly as the file described it, which is what a timeline seek
    // needs: a beam left lit would make a scrubbed frame depend on how the playhead got there.
    s.staging.reset(&s.world, &s.params);
    CHECK(visible->baseComponent(0) == Approx(1.0f));
    CHECK(rate->baseComponent(0) == Approx(10.0f));
}

TEST_CASE("a staging placement says so: a move told to put the body there, and a hidden body shown again",
          "[stage][director][placement][adr911]") {
    // ADR-911 (amended 2026-09-27). A follow camera reads its subject's past back only as far as the
    // body's last placement (`entity::Entity::placements`), so a placement staging makes and does not
    // declare is a camera gliding from where the body was to where it was put. Two steps place: a
    // moveTo with neither a speed nor a duration ("put it there"), and a show of a body that was
    // hidden. The controls are the steps beside them that do not: a hide, a moveTo given time -- the
    // three-frame entry GV3's flyby makes out of sight is one, and the show after it is what places
    // the craft -- and a show of what is already drawn.
    stage::StepDesc hide = step(stage::StepKind::Hide, "off");
    stage::StepDesc put = step(stage::StepKind::MoveTo, "put");
    put.point = glm::vec3(30.0f, 20.0f, -10.0f); // neither a speed nor a duration
    stage::StepDesc enter = step(stage::StepKind::MoveTo, "enter");
    enter.point = glm::vec3(60.0f, 20.0f, -10.0f);
    enter.duration = lit(0.05f);
    stage::StepDesc show = step(stage::StepKind::Show, "on");
    stage::StepDesc fly = step(stage::StepKind::MoveTo, "fly");
    fly.point = glm::vec3(0.0f, 20.0f, -10.0f);
    fly.duration = lit(1.0f);
    stage::StepDesc again = step(stage::StepKind::Show, "again");
    Stage s({animal("hero", {})}, {{"hero", glm::vec3(0.0f)}}, oneCue({hide, put, enter, show, fly, again}));
    const entity::Entity* hero = s.world.find("hero");
    REQUIRE(hero != nullptr);
    const params::IParameter* visible = s.params.find("nodes/hero/visible");
    REQUIRE(visible != nullptr);
    REQUIRE(hero->placements() == 0);
    s.staging.start("test", s.time);

    struct Change {
        glm::vec3 position{0.0f};
        float visible = 0.0f;
        glm::vec3 stepBefore{0.0f}; // where the body was the step before
    };
    std::vector<Change> changes;
    std::uint32_t last = 0;
    glm::vec3 previous = s.where("hero");
    for (int i = 0; i < 150; ++i) {
        s.tick(1.0 / 60.0);
        if (hero->placements() != last) {
            changes.push_back({s.where("hero"), visible->baseComponent(0), previous});
            last = hero->placements();
        }
        previous = s.where("hero");
    }
    CHECK(s.done() == std::vector<std::string>{"only/off", "only/put", "only/enter", "only/on", "only/fly", "only/again"});
    REQUIRE(changes.size() == 2);
    // The put: counted on the step the body landed on its point, from the origin, still hidden.
    CHECK(glm::length(changes[0].position - put.point) < 1e-4f);
    CHECK(glm::length(changes[0].stepBefore) < 1e-4f);
    CHECK(changes[0].visible == Approx(0.0f));
    // The show: counted on the step it was drawn again, where the three-frame entry left it.
    CHECK(glm::length(changes[1].position - enter.point) < 1e-3f);
    CHECK(changes[1].visible == Approx(1.0f));
    // And nothing else counted: the hide, the entry, the flight and the second show left it alone.
    CHECK(hero->placements() == 2);
    CHECK(glm::length(s.where("hero") - fly.point) < 0.01f);
    // A seek resets the director and the bodies together, and the count goes with them.
    s.world.reset();
    CHECK(hero->placements() == 0);
}

// ADR-241. The Inspector's promise is "everything that writes this parameter", and a scenario writes
// parameters no other layer can see -- a beam's visibility, a spawn rate, any absolute path a `set`
// step names. ADR-211 recorded the hole and declined to fill it; this is the query that fills it.
//
// The negative controls are the test. A query that answered "the director" about every path would
// pass the positive half while being useless, so: a parameter the scenario never touches must come
// back empty, and a role-relative target must come back empty *before* the role binds, because the
// path it resolves to does not exist until then.
TEST_CASE("the director can say which scenario writes a parameter", "[stage][director][inspector]") {
    stage::StepDesc hide = step(stage::StepKind::Hide, "off"); // role-relative: resolves to "visible"
    stage::StepDesc set = step(stage::StepKind::Set, "ramp");
    set.target = "particles/hero/spawnRate"; // absolute: knowable from the description alone
    set.to = lit(500.0f);
    Stage s({animal("hero", {})}, {{"hero", glm::vec3(0.0f)}}, oneCue({hide, set}));

    SECTION("an absolute target is known before anything runs") {
        const auto declared = s.staging.writersOf("particles/hero/spawnRate");
        REQUIRE(declared.size() == 1);
        CHECK(declared[0].scenario == "test");
        CHECK(declared[0].role.empty());
        CHECK_FALSE(declared[0].live);    // read off the description
        CHECK_FALSE(declared[0].running); // and honest that nothing is happening yet
        // The control: the role-relative step in the same cue is NOT reported yet, because its path
        // is not decidable. Reporting it here would mean the declared branch was matching on the
        // scenario rather than on the path.
        CHECK(s.staging.writersOf("nodes/hero/visible").empty());
    }

    SECTION("a role-relative target is named once it has been written") {
        s.staging.start("test", s.time);
        s.tick(0.1);
        const auto live = s.staging.writersOf("nodes/hero/visible");
        REQUIRE(live.size() == 1);
        CHECK(live[0].scenario == "test");
        CHECK(live[0].role == "actor"); // the cue's role, which is what an author would look for
        CHECK(live[0].live);
        // And the absolute path is still one answer rather than two, now that it has been both
        // declared and observed.
        CHECK(s.staging.writersOf("particles/hero/spawnRate").size() == 1);
    }

    SECTION("a parameter no scenario writes has no director behind it") {
        s.staging.start("test", s.time);
        s.tick(0.1);
        CHECK(s.staging.writersOf("nodes/hero/position").empty());
        CHECK(s.staging.writersOf("nodes/hero/scale").empty());
    }
}

// ---- target selection ---------------------------------------------------------------------------

namespace {

// A scenario that finds one animal and then waits, so what it picked is observable and nothing else
// happens. `pick` and the exclusions are what each test varies.
stage::StagingDesc finder(stage::Pick pick, float radius, bool excludeClaimed = true,
                          int cycles = 1, float clearance = 0.0f) {
    stage::QueryDesc q;
    q.bind = "target";
    q.tag = "animal";
    q.from = "actor";
    q.radius = lit(radius);
    q.clearance = lit(clearance);
    q.pick = pick;
    q.excludeClaimed = excludeClaimed;
    q.claim = true;

    stage::CueDesc cue;
    cue.role = "actor";
    cue.steps = {waitStep("beat", 0.1f)};

    stage::BeatDesc beat;
    beat.name = "acquire";
    beat.find = {q};
    beat.cues = {cue};

    stage::ActorDesc actor;
    actor.name = "star";
    actor.body = "hero";
    stage::ScenarioDesc sc;
    sc.name = "test";
    sc.actor = "star";
    sc.seed = 5u;
    sc.maxCycles = cycles;
    sc.searchInterval = 0.05;
    sc.beats = {std::move(beat)};
    stage::StagingDesc d;
    d.actors = {std::move(actor)};
    d.scenarios = {std::move(sc)};
    return d;
}

std::vector<entity::EntityDesc> herd() {
    return {animal("hero", {}), animal("near"), animal("far"), animal("rock", {"prop"})};
}
std::vector<std::pair<std::string, glm::vec3>> herdNodes() {
    return {{"hero", glm::vec3(0.0f)},
            {"near", glm::vec3(10.0f, 0.0f, 0.0f)},
            {"far", glm::vec3(90.0f, 0.0f, 0.0f)},
            {"rock", glm::vec3(2.0f, 0.0f, 0.0f)}};
}

} // namespace

TEST_CASE("findNearest picks the nearest, and farthest picks the other one",
          "[stage][director][query]") {
    Stage near(herd(), herdNodes(), finder(stage::Pick::Nearest, 500.0f));
    near.staging.start("test", near.time);
    near.tick(0.4);
    CHECK(near.boundTo("target") == std::vector<std::string>{"near"});

    // The negative control. Same world, same query, one field different: if the pick were ignored
    // the test above would pass against a director that always returned the first candidate.
    Stage far(herd(), herdNodes(), finder(stage::Pick::Farthest, 500.0f));
    far.staging.start("test", far.time);
    far.tick(0.4);
    CHECK(far.boundTo("target") == std::vector<std::string>{"far"});
}

TEST_CASE("a query filters on the tag, and never picks something that is not one",
          "[stage][director][query]") {
    // `rock` is two metres away -- nearer than anything else -- and tagged `prop`. A director that
    // ignored the tag would pick it every time.
    Stage s(herd(), herdNodes(), finder(stage::Pick::Nearest, 500.0f));
    s.staging.start("test", s.time);
    s.tick(0.4);
    CHECK(s.boundTo("target") == std::vector<std::string>{"near"});
}

TEST_CASE("the search radius is respected", "[stage][director][query]") {
    // 50 m reaches `near` (10 m) and not `far` (90 m).
    Stage inside(herd(), herdNodes(), finder(stage::Pick::Farthest, 50.0f));
    inside.staging.start("test", inside.time);
    inside.tick(0.4);
    CHECK(inside.boundTo("target") == std::vector<std::string>{"near"});

    // And a radius that reaches nothing binds nothing, and the scenario ends rather than hanging.
    Stage outside(herd(), herdNodes(), finder(stage::Pick::Nearest, 2.0f));
    outside.staging.start("test", outside.time);
    outside.tick(0.4);
    CHECK(outside.boundTo("target").empty());
    CHECK_FALSE(outside.staging.running("test"));
}

TEST_CASE("a claimed target is not offered to the next cycle", "[stage][director][claim]") {
    // Two cycles, and the claim is never released -- so the second must find the *other* animal.
    // This is "two actors never grab the same animal", asserted at the level the rule lives at.
    Stage s(herd(), herdNodes(), finder(stage::Pick::Nearest, 500.0f, true, 2));
    s.staging.start("test", s.time);
    s.tick(1.0);
    const auto picked = s.boundTo("target");
    INFO("picked: " << (picked.empty() ? "" : picked[0]) << ", "
                    << (picked.size() > 1 ? picked[1] : ""));
    REQUIRE(picked.size() == 2);
    CHECK(picked[0] == "near");
    CHECK(picked[1] == "far");
    CHECK(picked[0] != picked[1]);
}

TEST_CASE("without the exclusion, the same target is picked twice", "[stage][director][claim]") {
    // The negative control for the claim. If claiming did nothing, the test above would pass
    // whenever the nearest animal happened to be different on the second pass.
    Stage s(herd(), herdNodes(), finder(stage::Pick::Nearest, 500.0f, false, 2));
    s.staging.start("test", s.time);
    s.tick(1.0);
    const auto picked = s.boundTo("target");
    REQUIRE(picked.size() == 2);
    CHECK(picked[0] == "near");
    CHECK(picked[1] == "near");
}

TEST_CASE("the search does not scan the scene every frame", "[stage][director][performance][needs-lock]") {
    // The brief's performance requirement, as a measurement rather than a promise. Sixty frames at
    // a half-second search interval is at most three rebuilds, and the candidate set is the tagged
    // entities rather than everything in the world.
    stage::StagingDesc d = finder(stage::Pick::Nearest, 500.0f, true, 1);
    d.scenarios[0].searchInterval = 0.5;
    d.scenarios[0].beats[0].cues[0].steps[0].duration = lit(1.0f);
    Stage s(herd(), herdNodes(), std::move(d));
    s.staging.start("test", s.time);
    s.tick(1.0); // 60 frames
    INFO("searches " << s.staging.report().searches << ", candidates "
                     << s.staging.report().candidates << ", tested " << s.staging.report().tested);
    CHECK(s.staging.report().searches <= 3);
    // Three animals are tagged; `hero` and `rock` are not.
    CHECK(s.staging.report().candidates == 2);
    CHECK(s.staging.report().tested <= 6);
}

// ---- failure cases ------------------------------------------------------------------------------

TEST_CASE("no valid target leaves the director idle and restartable", "[stage][director][failure]") {
    Stage s({animal("hero", {})}, {{"hero", glm::vec3(0.0f)}},
            finder(stage::Pick::Nearest, 500.0f));
    s.staging.start("test", s.time);
    s.tick(0.5);
    CHECK_FALSE(s.staging.running("test"));
    CHECK(s.staging.report().unbound == 1);
    // Not stuck: restartable, and it fails the same way rather than a different one.
    CHECK(s.staging.start("test", s.time));
    s.tick(0.5);
    CHECK_FALSE(s.staging.running("test"));
    CHECK(s.staging.report().unbound == 2);
}

TEST_CASE("a target that vanishes mid-sequence ends its cue, not the shot",
          "[stage][director][failure]") {
    // The target is retired by a `retire` step and then a later step still names it. A director that
    // stopped dead the first time a target went away would be a director nobody could ship.
    stage::QueryDesc q;
    q.bind = "target";
    q.tag = "animal";
    q.from = "actor";
    q.radius = lit(500.0f);

    stage::StepDesc lift = step(stage::StepKind::MoveTo, "lift");
    lift.role = "target";
    lift.toRole = "actor";
    lift.duration = lit(0.3f);
    stage::StepDesc gone = step(stage::StepKind::Retire, "vanish");
    gone.role = "target";
    stage::StepDesc after = step(stage::StepKind::MoveTo, "after");
    after.role = "target";
    after.toRole = "nobody"; // a role nothing ever bound: the destination cannot resolve
    after.duration = lit(0.2f);

    stage::CueDesc targetCue;
    targetCue.role = "target";
    targetCue.steps = {lift, gone, after};
    stage::CueDesc actorCue;
    actorCue.role = "actor";
    actorCue.steps = {waitStep("hold", 0.8f)};

    stage::BeatDesc beat;
    beat.name = "abduct";
    beat.find = {q};
    beat.cues = {actorCue, targetCue};

    stage::ActorDesc actor;
    actor.name = "star";
    actor.body = "hero";
    stage::ScenarioDesc sc;
    sc.name = "test";
    sc.actor = "star";
    sc.maxCycles = 1;
    sc.beats = {beat};
    stage::StagingDesc d;
    d.actors = {actor};
    d.scenarios = {sc};

    Stage s(herd(), herdNodes(), std::move(d));
    s.staging.start("test", s.time);
    s.tick(1.2);
    // The step that could not resolve failed and said so; the beat still ended; the shot is over
    // rather than hung.
    CHECK(s.staging.report().stepsFailed >= 1);
    CHECK(s.staging.report().retired == 1);
    CHECK_FALSE(s.staging.running("test"));
    CHECK(s.staging.retired() == std::vector<std::string>{"near"});
}

TEST_CASE("a route that does not exist fails the step rather than reading as arrival",
          "[stage][director][failure]") {
    // `travel: "walk"` hands the move to ADR-096, which routes it over the navigation layer. A
    // provider that refuses every destination is what "path unavailable" looks like from here, and
    // the director has to hear it: a queue that drained is not the same claim as a body that
    // arrived, and treating them the same is the silent no-op this project keeps finding.
    struct NoRoute final : entity::IPathProvider {
        [[nodiscard]] entity::RouteStatus route(glm::vec2, glm::vec2,
                                                std::vector<glm::vec2>&) const override {
            return entity::RouteStatus::Unreachable;
        }
        [[nodiscard]] glm::vec2 steer(glm::vec2, glm::vec2, float) const override { return {}; }
        [[nodiscard]] float groundHeight(glm::vec2) const override { return 0.0f; }
    };
    NoRoute blocked;

    stage::StepDesc move = step(stage::StepKind::MoveTo, "walkThere");
    move.travel = stage::Travel::Walk;
    move.point = glm::vec3(50.0f, 0.0f, 0.0f);
    move.speed = lit(4.0f);
    Stage s({animal("hero", {})}, {{"hero", glm::vec3(0.0f)}}, oneCue({move, waitStep("after", 0.1f)}));
    s.world.setPathProvider(&blocked);
    s.staging.start("test", s.time);
    s.tick(1.0);
    INFO("done: " << s.done().size() << ", failed: " << s.staging.report().stepsFailed);
    CHECK(s.staging.report().stepsFailed == 1);
    // And the reason came through rather than being flattened to "something went wrong".
    bool sawReason = false;
    for (const stage::StageEvent& e : s.staging.log()) {
        if (e.kind == stage::StageEventKind::StepFailed) {
            INFO("reason: " << e.detail);
            sawReason = sawReason || e.detail == "unreachable";
        }
    }
    CHECK(sawReason);
    CHECK(s.where("hero").x < 1.0f); // it never set off
    CHECK_FALSE(s.staging.running("test"));
}

TEST_CASE("a route that does exist is not reported as a failure", "[stage][director][failure]") {
    // The negative control. Without it the test above would pass against a director that called
    // every walk a failure.
    stage::StepDesc move = step(stage::StepKind::MoveTo, "walkThere");
    move.travel = stage::Travel::Walk;
    move.point = glm::vec3(4.0f, 0.0f, 0.0f);
    move.speed = lit(8.0f);
    move.tolerance = lit(0.6f);
    Stage s({animal("hero", {})}, {{"hero", glm::vec3(0.0f)}}, oneCue({move}));
    s.staging.start("test", s.time);
    s.tick(3.0);
    INFO("arrived at x = " << s.where("hero").x << ", failures " << s.staging.report().stepsFailed);
    CHECK(s.staging.report().stepsFailed == 0);
    CHECK(s.done() == std::vector<std::string>{"only/walkThere"});
    CHECK(s.where("hero").x > 3.0f);
}

TEST_CASE("an actor that is not there fails the step rather than the process",
          "[stage][director][failure]") {
    stage::StepDesc move = step(stage::StepKind::MoveTo, "go");
    move.point = glm::vec3(10.0f);
    move.duration = lit(0.2f);
    // The actor names an entity the world does not contain.
    Stage s({animal("someone-else", {})}, {{"someone-else", glm::vec3(0.0f)}},
            oneCue({move}, "ghost"));
    s.staging.start("test", s.time);
    s.tick(0.5);
    CHECK(s.staging.report().stepsFailed >= 1);
    CHECK_FALSE(s.staging.running("test"));
}

TEST_CASE("cancelling a scenario drops every claim and every hold", "[stage][director][failure]") {
    stage::StagingDesc d = finder(stage::Pick::Nearest, 500.0f, true, 1);
    d.scenarios[0].beats[0].cues[0].steps[0].duration = lit(10.0f);
    Stage s(herd(), herdNodes(), std::move(d));
    s.staging.start("test", s.time);
    s.tick(0.3);
    REQUIRE(s.staging.running("test"));
    REQUIRE(s.staging.binding("test", "target") == "near");

    CHECK(s.staging.stop("test", s.time));
    CHECK_FALSE(s.staging.running("test"));
    // The claim is gone, which a second run proves by picking the same animal again -- if the claim
    // had survived the cancellation it would have to pick `far`.
    CHECK(s.staging.start("test", s.time));
    s.tick(0.3);
    CHECK(s.staging.binding("test", "target") == "near");
}

TEST_CASE("cancelling a scenario lets go of the body it was holding",
          "[stage][director][failure]") {
    // A `stop` that left a cow twenty metres in the air, held by a shot that is over, is exactly the
    // permanently-broken state the brief asks the director not to end up in. Asserted by moving a
    // body first -- so the hold is real and the release is a change -- rather than by checking a
    // flag that was never set.
    stage::StepDesc move = step(stage::StepKind::MoveTo, "go");
    move.point = glm::vec3(0.0f, 40.0f, 0.0f);
    move.duration = lit(10.0f);
    Stage s({animal("hero", {})}, {{"hero", glm::vec3(0.0f)}}, oneCue({move}));
    s.staging.start("test", s.time);
    s.tick(1.0);
    const entity::Entity* hero = s.world.find("hero");
    REQUIRE(hero != nullptr);
    REQUIRE(hero->directorMotion().active);
    REQUIRE(hero->state().driven);
    const glm::vec3 held = hero->state().position();
    REQUIRE(held.y > 0.5f); // it really is off the ground

    s.staging.stop("test", s.time);
    CHECK_FALSE(hero->directorMotion().active);
    s.tick(0.1);
    // Released: the body is its own again, and it kept where the shot left it rather than snapping
    // back to the anchor -- because a director writes `travel`, which persists.
    CHECK_FALSE(hero->state().driven);
    CHECK(hero->state().position().y == Approx(held.y).margin(0.5));
}

TEST_CASE("a scenario can be cued by a signal, and stopped by one",
          "[stage][director][signals]") {
    // The brief asks the director to operate on "existing audio/event systems". It already does:
    // the signal bus carries every musical event, analysis band, OSC message and MIDI note under a
    // name, so this is two fields rather than a subsystem.
    stage::StagingDesc d = oneCue({waitStep("hold", 30.0f)});
    d.scenarios[0].startOn = "audio.beat";
    d.scenarios[0].stopOn = "song.end";
    Stage s({animal("hero", {})}, {{"hero", glm::vec3(0.0f)}}, std::move(d));

    s.tick(0.5);
    CHECK_FALSE(s.staging.running("test")); // nothing has fired

    s.fire("audio.beat");
    s.tick(0.1);
    CHECK(s.staging.running("test"));

    s.fire("song.end");
    s.tick(0.1);
    CHECK_FALSE(s.staging.running("test"));
}

TEST_CASE("a scenario cued by a signal does not start on a different one",
          "[stage][director][signals]") {
    // The negative control: without it the test above would pass against a director that started
    // on any event at all.
    stage::StagingDesc d = oneCue({waitStep("hold", 30.0f)});
    d.scenarios[0].startOn = "audio.beat";
    Stage s({animal("hero", {})}, {{"hero", glm::vec3(0.0f)}}, std::move(d));
    s.fire("audio.onset");
    s.tick(0.5);
    CHECK_FALSE(s.staging.running("test"));
}

TEST_CASE("the same seed and the same world decide the same way", "[stage][director][determinism]") {
    // Determinism is non-negotiable (ADR-091): identical seed and configuration must produce
    // identical behaviour, or an offline render is not a render of what was played.
    const auto run = [] {
        stage::StagingDesc d = finder(stage::Pick::Random, 500.0f, true, 3);
        Stage s(herd(), herdNodes(), std::move(d));
        s.staging.start("test", s.time);
        s.tick(2.0);
        return std::make_pair(s.boundTo("target"), s.where("hero"));
    };
    const auto a = run();
    const auto b = run();
    CHECK(a.first == b.first);
    CHECK(a.second == b.second);
    CHECK_FALSE(a.first.empty());
}

// ---- serialisation ------------------------------------------------------------------------------

TEST_CASE("a staging description round-trips through JSON", "[stage][director][json]") {
    // Everything in the format is authorable, because the architectural claim is that a different
    // sequence needs no new C++. A field that did not round-trip would be a field an editor's save
    // silently dropped.
    stage::StagingDesc d = finder(stage::Pick::Farthest, 123.0f, false, 4, 7.5f);
    d.scenarios[0].params = {{"speed", 12.0f, 0.0f, 40.0f}};
    stage::StepDesc move = step(stage::StepKind::MoveTo, "go");
    move.toRole = "target";
    move.height = stage::bound("speed", 3.0f);
    move.spin = lit(90.0f);
    move.aboveGround = true;
    d.scenarios[0].beats[0].cues[0].steps.push_back(move);

    const nlohmann::json j = stage::stagingToJson(d);
    const auto back = stage::stagingFromJson(j);
    REQUIRE(back.has_value());
    REQUIRE(back->scenarios.size() == 1);
    const stage::ScenarioDesc& s = back->scenarios[0];
    CHECK(s.name == "test");
    CHECK(s.actor == "star");
    CHECK(s.maxCycles == 4);
    REQUIRE(s.beats.size() == 1);
    REQUIRE(s.beats[0].find.size() == 1);
    CHECK(s.beats[0].find[0].pick == stage::Pick::Farthest);
    CHECK(s.beats[0].find[0].radius.literal == Approx(123.0f));
    CHECK(s.beats[0].find[0].clearance.literal == Approx(7.5f));
    CHECK_FALSE(s.beats[0].find[0].excludeClaimed);
    REQUIRE(s.beats[0].cues[0].steps.size() == 2);
    const stage::StepDesc& round = s.beats[0].cues[0].steps[1];
    CHECK(round.kind == stage::StepKind::MoveTo);
    CHECK(round.toRole == "target");
    CHECK(round.height.param == "speed");
    CHECK(round.spin.literal == Approx(90.0f));
    CHECK(round.aboveGround);
    CHECK(stage::stagingToJson(*back) == j);
}

TEST_CASE("a value naming a parameter the scenario never declared is refused",
          "[stage][director][json]") {
    // A parameter that silently read zero would be a hover duration of nothing and a search radius
    // of nothing -- which looks exactly like a director that is broken for a reason nobody can find.
    stage::StagingDesc d = finder(stage::Pick::Nearest, 10.0f);
    d.scenarios[0].beats[0].find[0].radius = stage::bound("noSuchKnob");
    stage::Staging staging;
    const auto ok = staging.setDesc(std::move(d));
    REQUIRE_FALSE(ok.has_value());
    CHECK_THAT(ok.error().message, ContainsSubstring("noSuchKnob"));
}

TEST_CASE("two cues that take their height from each other are refused",
          "[stage][director][json]") {
    // Not hypothetical: the shipped abduction was shaped exactly like this. The saucer hovered
    // `hoverHeight` above the cow while the cow rose to `liftHeight` under the saucer, and each
    // frame both read the other's new height -- measured, the pair climbed to 488 m in four and a
    // half seconds. It had been invisible because `ground` was pinning the cow to the terrain, so
    // fixing grounding is what exposed it.
    stage::StepDesc up = step(stage::StepKind::MoveTo, "lift");
    up.role = "target";
    up.toRole = "actor";
    up.height = lit(-3.0f);
    up.duration = lit(2.0f);
    stage::StepDesc over = step(stage::StepKind::Follow, "hold");
    over.role = "actor";
    over.toRole = "target";
    over.height = lit(20.0f);
    over.duration = lit(2.0f);

    const auto build = [&](bool anchored) {
        stage::StepDesc craft = over;
        craft.aboveGround = anchored;
        stage::CueDesc a;
        a.role = "actor";
        a.steps = {craft};
        stage::CueDesc b;
        b.role = "target";
        b.steps = {up};
        stage::BeatDesc beat;
        beat.name = "abduct";
        beat.cues = {a, b};
        stage::ActorDesc actor;
        actor.name = "star";
        actor.body = "hero";
        stage::ScenarioDesc sc;
        sc.name = "test";
        sc.actor = "star";
        sc.maxCycles = 1;
        sc.beats = {beat};
        stage::StagingDesc d;
        d.actors = {actor};
        d.scenarios = {sc};
        return d;
    };

    stage::Staging loop;
    const auto refused = loop.setDesc(build(false));
    REQUIRE_FALSE(refused.has_value());
    CHECK_THAT(refused.error().message, ContainsSubstring("height"));
    CHECK_THAT(refused.error().message, ContainsSubstring("aboveGround"));

    // The negative control, and the fix: anchoring one end to the terrain breaks the cycle, and the
    // *horizontal* half of the coupling -- a craft following a target that walks -- is untouched.
    stage::Staging fixed;
    CHECK(fixed.setDesc(build(true)).has_value());
}

TEST_CASE("a beat naming a beat that is not there is refused", "[stage][director][json]") {
    stage::StagingDesc d = finder(stage::Pick::Nearest, 10.0f);
    d.scenarios[0].beats[0].then = "nowhere";
    stage::Staging staging;
    const auto ok = staging.setDesc(std::move(d));
    REQUIRE_FALSE(ok.has_value());
    CHECK_THAT(ok.error().message, ContainsSubstring("nowhere"));
}

// ---- ADR-928 / ADR-930: the beat's clock, a step's component, and a scenario cued on another's beat --

TEST_CASE("a beat with a clock begins on the first frame at or after it, and one without does not wait",
          "[stage][director][setpiece][time]") {
    // Two beats: a short wait, then a beat clocked to 1.0 s. Without the clock the second beat would
    // begin a frame after the wait ends (~0.2 s); with it, on the frame at 1.0 s exactly.
    const auto run = [](bool clocked) {
        stage::StagingDesc d = oneCue({waitStep("short", 0.2f)});
        stage::BeatDesc later;
        later.name = "later";
        stage::CueDesc c;
        c.role = "actor";
        c.steps = {waitStep("hold", 0.1f)};
        later.cues = {c};
        if (clocked) {
            later.startAt = lit(1.0f);
        }
        d.scenarios[0].beats.push_back(later);
        Stage s({animal("hero", {})}, {{"hero", glm::vec3(0.0f)}}, std::move(d));
        s.staging.start("test", s.time);
        double entered = -1.0;
        for (int f = 0; f < 120 && entered < 0.0; ++f) {
            s.tick(1.0 / 60.0);
            for (const stage::StageEvent& e : s.staging.events()) {
                if (e.kind == stage::StageEventKind::Beat && e.beat == "later") {
                    entered = e.time;
                }
            }
        }
        return entered;
    };
    const double clocked = run(true);
    const double unclocked = run(false);
    CHECK(clocked == Approx(1.0).margin(1e-6));
    CHECK(unclocked < 0.5); // the control: the clock is what held it
}

TEST_CASE("a step whose duration is a whole number of frames ends on that frame however the instant was computed",
          "[stage][director][time][adr928]") {
    // ADR-928. A frame's instant is computed three ways: `i * dt` by a trace, `k / fps` by a render's
    // clock, `target - m * dt` counted back by a seek's replay. A 3.5 s wait is 210 frames, and 3.5 is
    // exact as a float, so the step's end sits on a frame boundary and the instants' last bits decide.
    constexpr double dt = 1.0 / 60.0;
    constexpr long kFrames = 210;
    constexpr long kTarget = 9000;
    const std::function<double(long)> play = [](long f) { return static_cast<double>(f) * dt; };
    const std::function<double(long)> clock = [](long f) { return static_cast<double>(f) / 60.0; };
    const std::function<double(long)> replay = [](long f) {
        return (static_cast<double>(kTarget) / 60.0) - (static_cast<double>(kTarget - f) * dt);
    };
    // The control: the raw comparison really does disagree between the three somewhere. Without it,
    // "the three paths agree" could be three paths that never differed.
    long witness = -1;
    for (long k = 1; k + kFrames < kTarget && witness < 0; ++k) {
        const bool a = play(k + kFrames) - play(k) >= 3.5;
        const bool b = clock(k + kFrames) - clock(k) >= 3.5;
        const bool c = replay(k + kFrames) - replay(k) >= 3.5;
        if (a != b || b != c) {
            witness = k;
        }
    }
    INFO("the first start frame on which the raw comparison disagrees: " << witness);
    REQUIRE(witness > 0);

    // The director started on that frame, on each path: the beat after the wait is entered on one frame.
    const auto enteredOn = [&](const std::function<double(long)>& instant) -> long {
        stage::StagingDesc d = oneCue({waitStep("hold", 3.5f)});
        stage::BeatDesc after;
        after.name = "after";
        stage::CueDesc c;
        c.role = "actor";
        c.steps = {waitStep("rest", 0.1f)};
        after.cues = {c};
        d.scenarios[0].beats.push_back(after);
        Stage s({animal("hero", {})}, {{"hero", glm::vec3(0.0f)}}, std::move(d));
        REQUIRE(s.staging.start("test", instant(witness)));
        for (long f = witness; f < witness + kFrames + 30; ++f) {
            s.params.resetFinals();
            s.bus.clearEvents();
            stage::StageContext sc;
            sc.time = instant(f);
            sc.dt = dt;
            sc.world = &s.world;
            sc.params = &s.params;
            sc.bus = &s.bus;
            s.staging.update(sc);
            for (const stage::StageEvent& e : s.staging.events()) {
                if (e.kind == stage::StageEventKind::Beat && e.beat == "after") {
                    return f;
                }
            }
            entity::EntityUpdate u;
            u.time = sc.time;
            u.dt = dt;
            u.frameIndex = static_cast<std::uint64_t>(f);
            u.bus = &s.bus;
            u.distanceDetail = false;
            s.world.update(u, s.params);
        }
        return -1;
    };
    const long a = enteredOn(play);
    const long b = enteredOn(clock);
    const long c = enteredOn(replay);
    INFO("entered on frame " << a << " (i * dt), " << b << " (k / fps), " << c << " (target - m * dt), started on "
                             << witness);
    CHECK(a == b);
    CHECK(b == c);
    // And on the frame the duration names: the wait ends 210 frames after it began, and the hand-off to
    // the next beat is the frame after that.
    CHECK(a - witness >= kFrames);
    CHECK(a - witness <= kFrames + 1);
}

TEST_CASE("a set step writes the component it names and no other", "[stage][director][setpiece]") {
    stage::StepDesc blue = step(stage::StepKind::Set, "blue");
    blue.target = "fx/tint/color"; // absolute: a vector parameter nobody else writes
    blue.to = lit(5.0f);
    blue.component = 2;
    stage::StepDesc red = step(stage::StepKind::Set, "red"); // the control: the default is component 0
    red.target = "fx/tint/color";
    red.to = lit(3.0f);
    Stage s({animal("hero", {})}, {{"hero", glm::vec3(0.0f)}}, oneCue({blue, red}));
    s.params.add(v3("fx/tint/color", glm::vec3(0.2f), 0.0f, 10.0f));
    s.staging.start("test", s.time);
    s.tick(0.1);
    const params::IParameter* colour = s.params.find("fx/tint/color");
    REQUIRE(colour != nullptr);
    CHECK(colour->baseComponent(0) == Approx(3.0f));
    CHECK(colour->baseComponent(1) == Approx(0.2f)); // untouched
    CHECK(colour->baseComponent(2) == Approx(5.0f));
    // And a reset gives every component back.
    s.staging.reset(&s.world, &s.params);
    CHECK(colour->baseComponent(0) == Approx(0.2f));
    CHECK(colour->baseComponent(2) == Approx(0.2f));
}

TEST_CASE("a scenario can start on another scenario's beat, without a bus", "[stage][director][setpiece][signals]") {
    // "setpiece/east/beam"-style: B starts the frame after A enters its beat "go". No bus at all in
    // the context -- the cue is read off the director's own last frame, which a seek replays.
    stage::StagingDesc d = oneCue({waitStep("lead", 0.3f)});
    stage::BeatDesc go;
    go.name = "go";
    stage::CueDesc c;
    c.role = "actor";
    c.steps = {waitStep("hold", 1.0f)};
    go.cues = {c};
    d.scenarios[0].beats.push_back(go);
    d.scenarios[0].autoStart = true;
    stage::ScenarioDesc follower = d.scenarios[0];
    follower.name = "follower";
    follower.autoStart = false;
    follower.startOn = "test/go";
    follower.beats.resize(1);
    d.scenarios.push_back(follower);
    Stage s({animal("hero", {})}, {{"hero", glm::vec3(0.0f)}}, std::move(d));
    double went = -1.0;
    double followed = -1.0;
    for (int f = 0; f < 60; ++f) {
        stage::StageContext sc;
        sc.time = s.time;
        sc.dt = 1.0 / 60.0;
        sc.world = &s.world;
        sc.params = &s.params;
        sc.bus = nullptr; // the point
        s.staging.update(sc);
        for (const stage::StageEvent& e : s.staging.events()) {
            if (e.kind == stage::StageEventKind::Beat && e.scenario == "test" && e.beat == "go" && went < 0.0) {
                went = e.time;
            }
            if (e.kind == stage::StageEventKind::Started && e.scenario == "follower" && followed < 0.0) {
                followed = e.time;
            }
        }
        s.time += 1.0 / 60.0;
    }
    REQUIRE(went > 0.0);
    CHECK(followed == Approx(went + (1.0 / 60.0)).margin(1e-6));
    // The control: a name that is not a beat of anything never starts it.
    stage::StagingDesc e = oneCue({waitStep("lead", 0.3f)});
    e.scenarios[0].autoStart = true;
    stage::ScenarioDesc never = e.scenarios[0];
    never.name = "never";
    never.autoStart = false;
    never.startOn = "test/nothing";
    e.scenarios.push_back(never);
    Stage t({animal("hero", {})}, {{"hero", glm::vec3(0.0f)}}, std::move(e));
    t.tick(1.0);
    CHECK_FALSE(t.staging.running("never"));
}

TEST_CASE("a signal id cached against one bus is not read against another", "[stage][director][signals]") {
    // A seek's replay hands the director its own bus (ADR-870). A scenario cued on a signal the two
    // buses number differently must be looked up again, not read at the other bus's index.
    stage::StagingDesc d = oneCue({waitStep("hold", 30.0f)});
    d.scenarios[0].startOn = "cue.late";
    Stage s({animal("hero", {})}, {{"hero", glm::vec3(0.0f)}}, std::move(d));
    // Bus A: the signal at index 0. Resolved and cached there, never fired.
    signals::SignalBus a;
    a.declare("cue.late", 0.0f, 1.0f, true);
    // Bus B: two other events first, both FIRING, and the signal third, silent. Reading B at A's index
    // would read "other.0", which is firing, and start the scenario for a signal that never came.
    signals::SignalBus b;
    const auto o0 = b.declare("other.0", 0.0f, 1.0f, true);
    const auto o1 = b.declare("other.1", 0.0f, 1.0f, true);
    b.declare("cue.late", 0.0f, 1.0f, true);
    b.setEvent(o0, true);
    b.setEvent(o1, true);
    for (const signals::SignalBus* bus : {&a, &b}) {
        stage::StageContext sc;
        sc.time = s.time;
        sc.dt = 1.0 / 60.0;
        sc.world = &s.world;
        sc.params = &s.params;
        sc.bus = bus;
        s.staging.update(sc);
        s.time += 1.0 / 60.0;
    }
    CHECK_FALSE(s.staging.running("test"));
}

TEST_CASE("ADR-984: a body given back is where it was bound, facing as it was, placed, with what the scenario "
          "wrote given back",
          "[stage][director][adr984]") {
    const auto scenario = [](bool giveBack) {
        stage::QueryDesc q;
        q.bind = "target";
        q.name = "near";
        stage::StepDesc up = step(stage::StepKind::MoveTo, "lift");
        up.point = glm::vec3(10.0f, 12.0f, 3.0f); // up, and three metres aside, so the lift turns it
        up.duration = lit(0.3f);
        up.spin = lit(240.0f);
        stage::StepDesc dim = step(stage::StepKind::Set, "fade");
        dim.target = "spawnRate";
        dim.to = lit(0.0f);
        dim.duration = lit(0.1f);
        std::vector<stage::StepDesc> steps{up, dim, step(stage::StepKind::Hide, "gone"), waitStep("away", 0.2f)};
        if (giveBack) {
            steps.push_back(step(stage::StepKind::Return, "back"));
        }
        stage::CueDesc target;
        target.role = "target";
        target.steps = std::move(steps);
        stage::CueDesc actorCue;
        actorCue.role = "actor";
        actorCue.steps = {waitStep("hold", 1.5f)};
        stage::BeatDesc beat;
        beat.name = "abduct";
        beat.find = {q};
        beat.cues = {actorCue, target};
        stage::ActorDesc actor;
        actor.name = "star";
        actor.body = "hero";
        stage::ScenarioDesc sc;
        sc.name = "test";
        sc.actor = "star";
        sc.maxCycles = 1;
        sc.beats = {beat};
        stage::StagingDesc d;
        d.actors = {actor};
        d.scenarios = {sc};
        return d;
    };

    Stage s(herd(), herdNodes(), scenario(true));
    const entity::Entity* near = s.world.find("near");
    REQUIRE(near != nullptr);
    const glm::vec3 home = s.where("near");
    const float yaw = near->state().yaw;
    const std::uint32_t placed = near->placements();
    s.staging.start("test", s.time);
    s.tick(0.45);
    CHECK(s.where("near").y > 8.0f); // lifted
    CHECK(s.params.find("particles/near/spawnRate")->baseComponent(0) == 0.0f);
    s.tick(0.5);
    // Back where it was bound, facing as it did, as a placement, and the rate the scenario zeroed is 10
    // again (its authored value).
    CHECK(glm::length(s.where("near") - home) < 1e-4f);
    CHECK(near->state().yaw == Approx(yaw).margin(1e-5));
    CHECK(near->placements() == placed + 1);
    CHECK(s.params.find("particles/near/spawnRate")->baseComponent(0) == 10.0f);
    CHECK(s.params.find("nodes/near/visible")->baseComponent(0) == 1.0f); // hidden while away, shown again
    // And it stays there once the scenario has let it go.
    s.tick(1.5);
    CHECK_FALSE(s.staging.running("test"));
    CHECK(glm::length(s.where("near") - home) < 1e-4f);
    CHECK(s.staging.report().stepsFailed == 0);

    // The partner: the same scenario with no `return` leaves it where the lift put it.
    Stage kept(herd(), herdNodes(), scenario(false));
    kept.staging.start("test", kept.time);
    kept.tick(2.5);
    CHECK(kept.where("near").y > 8.0f);
}
