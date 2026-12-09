// ADR-2433 (Phase E, E-6): the Modulation tab's logic (the rows, the chain read-only, the draft, the source groups, the
// remove confirm) and its Session halves (a depth drag is one history entry, create and remove are one each) against a
// real engine and the operator session, with this thread as the host thread.

#include "api/session.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "params/serialization.hpp"
#include "ui/edit/modulation_logic.hpp"
#include "ui/edit/modulation_session.hpp"
#include "ui/session/tool_id.hpp"

#include <optional>
#include "ui/session/operator_session.hpp"
#include "ui/session/tool_ids.gen.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include <filesystem>
#include <thread>

using namespace avgen;
using Catch::Matchers::WithinAbs;
using nlohmann::json;
namespace ed = avgen::ui::edit;
namespace us = avgen::ui::session;
namespace tool = avgen::ui::session::tool;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace {

fs::path helixScene() { return fs::path(AVGEN_SOURCE_DIR) / "examples" / "helix" / "helix.scene.json"; }

struct Rig {
    app::Engine engine{app::EngineMode::Offline};
    app::EditSystem edits;
    api::LocalHost host{engine};
    std::unique_ptr<us::OperatorSession> op;
    std::unique_ptr<us::SessionClient> client;
    Rig() {
        REQUIRE(engine.loadFile(helixScene()).has_value());
        edits.attach(&engine);
        auto r = us::OperatorSession::create(host, engine, edits, us::operatorSessionOptions({}));
        REQUIRE(r.has_value());
        op = std::move(*r);
        op->session().pump();
        client = std::make_unique<us::SessionClient>(op->session());
    }
    // Frames until every call has been delivered (a rebind or structural call runs on the host thread, which is this one).
    void frames(int n = 4) {
        for (int i = 0; i < n || client->inFlight() > 0; ++i) {
            op->session().pump();
            client->beginFrame();
            if (i > 2000) {
                FAIL("a call never completed");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
    }
    // Routes whose source and target are the draft's.
    static std::vector<ed::RouteRow> mine(const ed::RouteList& list, const ed::RouteDraft& d) {
        std::vector<ed::RouteRow> out;
        for (const auto& row : list.rows) {
            if (row.source == d.source && row.target == d.target) {
                out.push_back(row);
            }
        }
        return out;
    }
    json read(const us::ToolId& t, json args = json::object()) {
        auto h = client->call(t, std::move(args));
        frames();
        REQUIRE(h.done());
        REQUIRE(h.result().success);
        return h.result().result;
    }
    // A target any helix scene has that a route can drive.
    std::string target() {
        const json hits = read(tool::parameter_search, json{{"modulatableOnly", true}, {"limit", 5}});
        REQUIRE(hits.contains("parameters"));
        REQUIRE_FALSE(hits.at("parameters").empty());
        return hits.at("parameters").front().at("path").get<std::string>();
    }
    std::string source() {
        const json sig = read(tool::signal_list, json{{"query", "bass"}, {"limit", 5}});
        REQUIRE_FALSE(sig.at("signals").empty());
        return sig.at("signals").front().at("name").get<std::string>();
    }
};

json listJson() {
    return json::parse(R"({"total":3,"masterGain":1.0,"routes":[
        {"index":0,"source":"audio.bass","target":"scene/volumeDensity","component":-1,"amount":0.5,"op":"add","polarity":"unipolar","enabled":true,"bound":true,"lastOutput":0.2,
         "chain":{"gain":2.0,"curve":"exp"},"liveness":{"verdict":"dead","findings":[{"rule":"route.silent","verdict":"dead","reason":"the stem is silent"}]}},
        {"index":1,"source":"audio.kick","target":"env/exposure","component":-1,"amount":-1.0,"op":"multiply","polarity":"bipolar","enabled":false,"bound":true,"chain":{},"liveness":{"verdict":"live","findings":[]}},
        {"index":2,"source":"graph.out","target":"scene/volumeDensity","component":0,"amount":1.0,"op":"add","polarity":"unipolar","enabled":true,"bound":false,"owner":"procedural graph","chain":{}},
        {"nonsense":true}]})");
}

} // namespace

namespace {
// The gate the UI draws for a tool while a show runs (availability.cpp's showGate, from the catalogue tier).
std::optional<us::Gate> showGateOf(const us::ToolId& t) {
    if (t.tierFor() == us::LiveTier::Safe) {
        return std::nullopt;
    }
    return us::Gate{us::GateState::Busy, "Not during a show: " + std::string(t.whyFor()), "Waits for the show to stop"};
}
} // namespace

TEST_CASE("The route list parses, filters by target and by a typed fragment", "[ui][edit][modulation][adr2433]") {
    const ed::RouteList list = ed::parseRouteList(listJson());
    REQUIRE(list.rows.size() == 3); // the malformed row is skipped
    CHECK(list.total == 3);
    CHECK(list.rows[0].title() == "audio.bass -> scene/volumeDensity");
    CHECK(list.rows[0].removable());
    CHECK_FALSE(list.rows[2].removable()); // a graph remakes its own route
    CHECK_FALSE(list.rows[2].bound);
    CHECK(ed::visibleRoutes(list.rows, "", "").size() == 3);
    CHECK(ed::visibleRoutes(list.rows, "scene/volumeDensity", "").size() == 2);
    CHECK(ed::visibleRoutes(list.rows, "", "KICK").size() == 1);
    CHECK(ed::visibleRoutes(list.rows, "", "procedural").size() == 1);
    CHECK(ed::visibleRoutes(list.rows, "env/exposure", "bass").empty());
    CHECK(ed::verdictText(list.rows[0]) == "dead: the stem is silent");
    CHECK(ed::verdictText(list.rows[1]).empty());
    CHECK(ed::parseRouteList(json::array()).rows.empty());
}

TEST_CASE("A chain reads as the stages that differ from a fresh chain, in the order they run", "[ui][edit][modulation][adr2433]") {
    const ed::RouteList list = ed::parseRouteList(listJson());
    const auto stages = ed::chainStages(list.rows[0].chain);
    REQUIRE(stages.size() == 2);
    CHECK(stages[0].name == "Gain");
    CHECK(stages[0].values == "gain 2");
    CHECK(stages[1].name == "Curve");
    CHECK(stages[1].values == "curve exp");
    CHECK(ed::chainStages(json::object()).empty());
    CHECK(ed::chainStages(avgen::params::chainToJson(avgen::params::ProcessorChain{})).empty()); // a fresh chain: a straight line
}

TEST_CASE("A draft is checked by the engine's own reader before anything is sent", "[ui][edit][modulation][adr2433]") {
    ed::RouteDraft d;
    CHECK_FALSE(ed::checkDraft(d).ok);
    d.source = "audio.bass";
    CHECK(ed::checkDraft(d).problem.find("target") != std::string::npos);
    d.target = "scene/volumeDensity";
    CHECK(ed::checkDraft(d).ok);
    d.amount = 9.0;
    CHECK_FALSE(ed::checkDraft(d).ok);
    d.amount = -3.0;
    d.setChain("gain", 2.0);
    d.setChain("curve", "exp");
    CHECK(ed::checkDraft(d).ok);
    d.setChain("curve", "not-a-curve");
    CHECK_FALSE(ed::checkDraft(d).ok); // the engine's reader names the bad value
    d.setChain("curve", "exp");
    d.setChain("notAChainKey", 1.0);
    CHECK(ed::checkDraft(d).problem.find("notAChainKey") != std::string::npos);
    d.clearChain("notAChainKey");
    d.op = "xor";
    CHECK_FALSE(ed::checkDraft(d).ok);

    ed::RouteDraft plain;
    plain.source = "a";
    plain.target = "b";
    const json args = ed::createArgs(plain);
    CHECK(args.size() == 3); // source, target, amount: defaults are not sent
    plain.op = "multiply";
    plain.polarity = "bipolar";
    plain.component = 1;
    plain.setChain("delayMs", 120.0);
    const json full = ed::createArgs(plain);
    CHECK(full.at("op") == "multiply");
    CHECK(full.at("polarity") == "bipolar");
    CHECK(full.at("component") == 1);
    CHECK(full.at("chain").at("delayMs") == 120.0);
    CHECK(ed::createLabel(plain) == "Route a -> b");
    CHECK(ed::opNames().size() == 5);
    CHECK_FALSE(ed::curveNames().empty());
}

TEST_CASE("Copying a route to a new one keeps only what its chain changes", "[ui][edit][modulation][adr2433]") {
    const ed::RouteList list = ed::parseRouteList(listJson());
    const ed::RouteDraft d = ed::draftFromRow(list.rows[0]);
    CHECK(d.source == "audio.bass");
    CHECK(d.amount == 0.5);
    CHECK(d.chain.size() == 2);
    CHECK(ed::checkDraft(d).ok);
}

TEST_CASE("Signals group by the first name segment, in the bus's order", "[ui][edit][modulation][adr2433]") {
    const json answer = json::parse(R"({"matched":4,"signals":[
        {"name":"audio.bass","value":0.1,"isEvent":false,"label":"Bass band"},
        {"name":"stem.drums.onset","value":0,"isEvent":true,"min":0,"max":1},
        {"name":"audio.treble","value":0.2,"isEvent":false},
        {"bogus":1}]})");
    const auto groups = ed::groupSignals(answer);
    REQUIRE(groups.size() == 2);
    CHECK(groups[0].name == "audio");
    CHECK(groups[0].rows.size() == 2);
    CHECK(groups[1].name == "stem");
    CHECK(groups[1].rows[0].isEvent);
    CHECK(ed::signalCount(groups) == 3);
}

TEST_CASE("A remove confirm is tied to the route it was armed on", "[ui][edit][modulation][adr2433]") {
    ed::RouteList list = ed::parseRouteList(listJson());
    ed::RemoveConfirm c;
    CHECK_FALSE(c.confirm(list.rows[0]).has_value()); // never armed: a stray click removes nothing
    c.arm(list.rows[0]);
    CHECK(c.armedFor(list.rows[0]));
    CHECK_FALSE(c.armedFor(list.rows[1]));
    CHECK(c.confirm(list.rows[1]) == std::nullopt); // the wrong row, and the confirm is spent
    CHECK_FALSE(c.armed());
    c.arm(list.rows[0]);
    CHECK(c.confirm(list.rows[0]) == 0);
    CHECK_FALSE(c.armed()); // spent by the click

    // Another route slides into index 0 (an earlier one was removed, an agent edited): the confirm drops.
    c.arm(list.rows[0]);
    std::vector<ed::RouteRow> after = {list.rows[1]};
    after[0].index = 0;
    c.reconcile(after);
    CHECK_FALSE(c.armed());
    c.arm(list.rows[0]);
    c.reconcile(list.rows); // unchanged: stays armed
    CHECK(c.armed());
}

TEST_CASE("A depth drag is one history entry; Esc commits nothing", "[ui][edit][modulation][session][adr2433]") {
    Rig r;
    ed::RouteWrites writes(*r.client);
    ed::RouteDraft draft;
    draft.source = r.source();
    draft.target = r.target();
    draft.amount = 0.5;
    const auto now = Clock::now();
    REQUIRE(writes.create(us::Gate::ok(), draft, now));
    r.frames();
    writes.poll(now);
    REQUIRE(writes.takeCreated());
    CHECK(r.edits.history().undoSize() == 1);

    const auto routeNow = [&] {
        const auto found = Rig::mine(ed::parseRouteList(r.read(tool::modulation_list)), draft);
        REQUIRE(found.size() == 1);
        return found[0];
    };
    const ed::RouteRow row = routeNow();
    CHECK_THAT(row.amount, WithinAbs(0.5, 1e-6));
    ed::DepthGesture g(*r.client);

    SECTION("press, drag, release") {
        REQUIRE(g.press(us::Gate::ok(), row, now));
        for (int i = 0; i < 20; ++i) {
            g.drag(0.5 + 0.05 * i);
            r.client->beginFrame();
        }
        CHECK(g.release(now));
        CHECK(r.edits.history().undoSize() == 2); // the create, and the drag
        CHECK(r.edits.history().undoLabel().find("Depth: ") == 0);
        CHECK_THAT(routeNow().amount, WithinAbs(1.45, 1e-5));
        CHECK_FALSE(g.active());
    }
    SECTION("a value past the range is clamped before it is sent") {
        REQUIRE(g.press(us::Gate::ok(), row, now));
        g.drag(40.0);
        CHECK_THAT(g.latest(), WithinAbs(8.0, 1e-9));
        r.client->beginFrame();
        CHECK(g.release(now));
    }
    SECTION("Esc puts the depth back and records nothing") {
        REQUIRE(g.press(us::Gate::ok(), row, now));
        g.drag(-3.0);
        r.client->beginFrame();
        g.cancel();
        CHECK(r.edits.history().undoSize() == 1);
        CHECK_THAT(routeNow().amount, WithinAbs(0.5, 1e-6));
        CHECK_FALSE(g.active());
    }
    SECTION("a show refuses the press, with the live overlay's reason, and writes nothing") {
        const auto busy = showGateOf(tool::modulation_set_depth);
        REQUIRE(busy.has_value());
        CHECK_FALSE(g.press(*busy, row, now));
        CHECK(g.phase() == ed::DepthGesture::Phase::Refused);
        REQUIRE(g.snapBack() != nullptr);
        CHECK_THAT(*g.snapBack(), WithinAbs(0.5, 1e-9));
        g.drag(3.0); // ignored
        r.client->beginFrame();
        REQUIRE(g.notice(now) != nullptr);
        CHECK(g.notice(now)->find("Not during a show") != std::string::npos);
        CHECK_FALSE(g.release(now));
        CHECK(r.edits.history().undoSize() == 1);
    }
    SECTION("the writer guard refuses the values at the session") {
        r.client->setWriteGate([] { return std::string("Claude is working"); });
        REQUIRE(g.press(us::Gate::ok(), row, now));
        g.drag(3.0);
        r.client->beginFrame();
        g.poll(now);
        REQUIRE(g.notice(now) != nullptr);
        CHECK(g.snapBack() != nullptr);
        g.release(now);
        CHECK(r.edits.history().undoSize() == 1);
        CHECK_THAT(routeNow().amount, WithinAbs(0.5, 1e-6));
    }
}

TEST_CASE("Create and remove are one history entry each, and a route can be switched off", "[ui][edit][modulation][session][adr2433]") {
    Rig r;
    ed::RouteWrites writes(*r.client);
    const auto now = Clock::now();
    ed::RouteDraft draft;
    draft.source = r.source();
    draft.target = r.target();
    draft.setChain("gain", 2.0);
    draft.setChain("delayMs", 120.0);

    SECTION("create carries the chain") {
        REQUIRE(writes.create(us::Gate::ok(), draft, now));
        r.frames();
        writes.poll(now);
        REQUIRE(writes.notice(now) != nullptr);
        CHECK_FALSE(writes.noticeIsError());
        CHECK(writes.takeCreated());
        CHECK(r.edits.history().undoSize() == 1);
        const auto found = Rig::mine(ed::parseRouteList(r.read(tool::modulation_list)), draft);
        REQUIRE(found.size() == 1);
        const auto stages = ed::chainStages(found[0].chain);
        REQUIRE(stages.size() == 2);
        CHECK(stages[0].values == "delayMs 120");

        SECTION("switch off, then remove") {
            REQUIRE(writes.setEnabled(us::Gate::ok(), found[0], false, now));
            r.frames();
            writes.poll(now);
            CHECK(r.edits.history().undoSize() == 2);
            CHECK_FALSE(Rig::mine(ed::parseRouteList(r.read(tool::modulation_list)), draft).at(0).enabled);
            REQUIRE(writes.remove(us::Gate::ok(), Rig::mine(ed::parseRouteList(r.read(tool::modulation_list)), draft).at(0), now));
            r.frames();
            writes.poll(now);
            CHECK(r.edits.history().undoSize() == 3);
            CHECK(Rig::mine(ed::parseRouteList(r.read(tool::modulation_list)), draft).empty());
            // Undo brings it back: remove is on the one history.
            REQUIRE(r.edits.execute(app::EditAction::Undo, r.engine));
            CHECK(Rig::mine(ed::parseRouteList(r.read(tool::modulation_list)), draft).size() == 1);
        }
    }
    SECTION("a draft the engine would refuse sends nothing") {
        draft.setChain("curve", "not-a-curve");
        CHECK_FALSE(writes.create(us::Gate::ok(), draft, now));
        REQUIRE(writes.notice(now) != nullptr);
        CHECK(writes.noticeIsError());
        CHECK(r.edits.history().undoSize() == 0);
    }
    SECTION("a show refuses create and remove with the reason, and nothing is queued") {
        const auto busy = showGateOf(tool::modulation_create);
        REQUIRE(busy.has_value());
        CHECK_FALSE(writes.create(*busy, draft, now));
        REQUIRE(writes.notice(now) != nullptr);
        CHECK(writes.notice(now)->find("Not during a show") != std::string::npos);
        r.frames();
        CHECK(r.edits.history().undoSize() == 0);
        CHECK(Rig::mine(ed::parseRouteList(r.read(tool::modulation_list)), draft).empty());
    }
}

TEST_CASE("A route's changes become only the fields that differ, and the chain goes whole", "[ui][edit][modulation][adr2434]") {
    ed::RouteRow row;
    row.index = 3;
    row.source = "audio.bass";
    row.target = "scene/volumeDensity";
    row.amount = 0.5;
    row.chain = json{{"gain", 2.0}, {"delayMs", 120.0}};
    ed::RouteDraft d = ed::draftFromRow(row);
    CHECK_FALSE(ed::setRouteArgs(row, d).changed); // nothing touched, nothing to send
    d.op = "multiply";
    ed::RouteEdit e = ed::setRouteArgs(row, d);
    REQUIRE(e.changed);
    CHECK(e.args == json{{"index", 3}, {"op", "multiply"}});
    d.polarity = "bipolar";
    d.source = "audio.mid";
    d.amount = 7.0; // the depth is never part of an edit
    d.setChain("gain", 3.0);
    e = ed::setRouteArgs(row, d);
    CHECK(e.args.at("source") == "audio.mid");
    CHECK(e.args.at("polarity") == "bipolar");
    CHECK_FALSE(e.args.contains("amount"));
    CHECK_FALSE(e.args.contains("target"));
    CHECK(e.args.at("chain") == json{{"gain", 3.0}, {"delayMs", 120.0}});
    d.chain = json::object(); // back to the default chain: `{}` is sent, which clears it
    CHECK(ed::setRouteArgs(row, d).args.at("chain") == json::object());
    CHECK(ed::editLabel(row) == "Edit route audio.bass -> scene/volumeDensity");
}

TEST_CASE("A route is edited in place through modulation.set_route as one history entry", "[ui][edit][modulation][session][adr2434]") {
    Rig r;
    ed::RouteWrites writes(*r.client);
    const auto now = Clock::now();
    ed::RouteDraft draft;
    draft.source = r.source();
    draft.target = r.target();
    REQUIRE(writes.create(us::Gate::ok(), draft, now));
    r.frames();
    writes.poll(now);
    REQUIRE(writes.takeCreated());
    const auto mineNow = [&] { return Rig::mine(ed::parseRouteList(r.read(tool::modulation_list)), draft).at(0); };
    const ed::RouteRow before = mineNow();
    REQUIRE(r.edits.history().undoSize() == 1);

    SECTION("the chain, op and polarity change together, and one Cmd+Z puts them back") {
        ed::RouteDraft edit = ed::draftFromRow(before);
        edit.op = "multiply";
        edit.polarity = "bipolar";
        edit.setChain("gain", 2.0);
        REQUIRE(writes.edit(us::Gate::ok(), before, edit, now));
        r.frames();
        writes.poll(now);
        REQUIRE(writes.notice(now) != nullptr);
        INFO(*writes.notice(now));
        CHECK_FALSE(writes.noticeIsError());
        CHECK(writes.takeEdited());
        CHECK(r.edits.history().undoSize() == 2);
        const ed::RouteRow after = mineNow();
        CHECK(after.op == "multiply");
        CHECK(after.polarity == "bipolar");
        CHECK(ed::chainStages(after.chain).size() == 1);
        REQUIRE(r.edits.execute(app::EditAction::Undo, r.engine));
        const ed::RouteRow undone = mineNow();
        CHECK(undone.op == before.op);
        CHECK(undone.polarity == before.polarity);
        CHECK(ed::chainStages(undone.chain).empty());
    }
    SECTION("a draft that changes nothing sends nothing") {
        CHECK_FALSE(writes.edit(us::Gate::ok(), before, ed::draftFromRow(before), now));
        REQUIRE(writes.notice(now) != nullptr);
        CHECK(writes.noticeIsError());
        CHECK(r.edits.history().undoSize() == 1);
    }
    SECTION("a source that does not resolve is refused by the engine and the route is as it was") {
        ed::RouteDraft edit = ed::draftFromRow(before);
        edit.source = "no.such.signal";
        REQUIRE(writes.edit(us::Gate::ok(), before, edit, now));
        r.frames();
        writes.poll(now);
        REQUIRE(writes.notice(now) != nullptr);
        CHECK(writes.noticeIsError());
        CHECK_FALSE(writes.takeEdited());
        CHECK(r.edits.history().undoSize() == 1);
        CHECK(mineNow().source == before.source);
    }
    SECTION("a show refuses the edit with the reason, and nothing is queued") {
        const auto busy = showGateOf(tool::modulation_set_route);
        REQUIRE(busy.has_value());
        ed::RouteDraft edit = ed::draftFromRow(before);
        edit.op = "max";
        CHECK_FALSE(writes.edit(*busy, before, edit, now));
        REQUIRE(writes.notice(now) != nullptr);
        CHECK(writes.notice(now)->find("Not during a show") != std::string::npos);
        r.frames();
        CHECK(r.edits.history().undoSize() == 1);
        CHECK(mineNow().op == before.op);
    }
}
