// ADR-2971..2973: the timeline.* tools, who arranged a group, and the organising pass. Through a real `api::Session` over
// a real `app::Engine`, with Studio's edit-history sink installed (the assistant's, which organises), so "one undo step"
// and "attributed to the caller" are read from the history and the transaction's call log, not assumed.

#include "ai/tool_api.hpp"
#include "api/session.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "seq/timeline_groups.hpp"
#include "seq/timeline_organise.hpp"
#include "ui/edit_history.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

std::string code(const api::CallResult& r) {
    if (r.error) {
        UNSCOPED_INFO(r.error->message);
    }
    return r.error ? ai::toolErrorCodeName(r.error->code) : "none";
}

json actor(const std::string& id, double from = 0.0, double to = 4.0) {
    return json{{"id", id},
                {"keys", json::array({json{{"time", from}, {"position", {0.0, 0.0, 0.0}}},
                                      json{{"time", to}, {"position", {0.0, 0.0, 4.0}}}})}};
}

api::CallOptions as(const std::string& role, const std::string& txn = {}) {
    api::CallOptions o;
    o.actor = api::Actor{role, {}};
    if (!txn.empty()) {
        o.transaction = txn;
    }
    return o;
}

// A Studio-agent session (so the runner's actor is honoured) over an empty project, with the assistant's sink.
struct Rig {
    fs::path root;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    app::EditSystem edits;
    std::unique_ptr<api::Session> s;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;
    bool organising = true;

    explicit Rig(const std::string& name, bool organise = true) : organising(organise) {
        root = fs::temp_directory_path() / ("avgen_tltools_" + name + "_" + std::to_string(getpid()));
        fs::remove_all(root);
        fs::create_directories(root);
        root = fs::weakly_canonical(root);
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::StudioAgent, "avgen-studio", "1"};
        o.permissions.readRoots = {root};
        o.permissions.writeRoots = {root};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
        ok("project.create", json{{"path", (root / "p" / "p.json").string()}, {"scene", "empty"}}, as("person"));
        edits.attach(&engine);
        sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, s->transactionSink());
        sink->setAuthor("Claude");
        sink->setOrganise(organise);
        REQUIRE(s->setTransactionSink(sink.get()).has_value());
    }
    ~Rig() {
        if (s) {
            (void)s->setTransactionSink(nullptr);
        }
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;

    api::CallResult call(const std::string& tool, const json& args, const api::CallOptions& o) { return s->call(tool, args, o); }
    api::CallResult ok(const std::string& tool, const json& args, const api::CallOptions& o) {
        auto r = call(tool, args, o);
        INFO(tool << ": " << code(r) << " " << r.summary << "\n" << args.dump().substr(0, 1500));
        REQUIRE(r.success);
        return r;
    }
    // Sets the cast as the person (one undo entry), replacing any.
    void cast(const json& actors, const api::CallOptions& o) {
        const json doc = ok("document.get", json{{"document", "project"}}, as("person")).result.at("content");
        json patch = json::array();
        if (doc.contains("sequence") && doc["sequence"].is_object()) {
            patch.push_back(json{{"op", "add"}, {"path", "/sequence/actors"}, {"value", actors}});
        } else {
            patch.push_back(json{{"op", "add"}, {"path", "/sequence"}, {"value", json{{"actors", actors}}}});
        }
        // In Studio the person's calls go through the person's own sink, which never organises; here one sink serves
        // both, so the person's setup turns it off.
        const bool person = o.actor && o.actor->role == "person" && !o.transaction;
        if (person) {
            sink->setOrganise(false);
        }
        ok("document.patch", json{{"document", "project"}, {"patch", patch}}, o);
        if (person) {
            sink->setOrganise(organising);
        }
    }
    json actorsNow() {
        const json doc = ok("document.get", json{{"document", "project"}}, as("person")).result.at("content");
        return doc.contains("sequence") ? doc["sequence"].value("actors", json::array()) : json::array();
    }
    void addActors(const std::vector<std::string>& ids, const api::CallOptions& o) {
        json now = actorsNow();
        for (const std::string& id : ids) {
            now.push_back(actor(id));
        }
        cast(now, o);
    }
    std::string begin() {
        const auto r = ok("transaction.begin", json{{"label", "a request"}}, as("assistant"));
        return r.result.at("id").get<std::string>();
    }
    api::CallResult commit(const std::string& id) { return ok("transaction.commit", json{{"id", id}}, as("assistant")); }
    const seq::TimelineGroups& groups() const { return engine.timelineGroups(); }
    std::optional<std::string> idOf(const std::string& name) const {
        for (const auto& [id, g] : groups().groups) {
            if (g.name == name) {
                return id;
            }
        }
        return std::nullopt;
    }
    std::vector<std::string> labels() const { return edits.history().labels(); }
    bool undo() { return edits.execute(app::EditAction::Undo, engine); }
};

std::vector<std::string> childIds(const seq::TrackGroup& g) {
    std::vector<std::string> out;
    for (const auto& m : g.children) {
        out.push_back(m.id);
    }
    return out;
}

} // namespace

// ---- the pure rules --------------------------------------------------------------------------------------------------

TEST_CASE("Group names come from track ids: the number goes, words are split and capitalised", "[timeline-tools]") {
    CHECK(seq::trackStem("alien_pop_0013") == "alien_pop");
    CHECK(seq::trackStem("walkerB_07") == "walkerB");
    CHECK(seq::trackStem("0042") == "0042");
    CHECK(seq::stemName("alien_pop") == "Alien pop");
    CHECK(seq::stemName("walkerB") == "Walker B");
    CHECK(seq::stemName("chorus-lights") == "Chorus lights");
}

TEST_CASE("The default plan groups tracks named alike, nests a shared first word and leaves a lone track",
          "[timeline-tools]") {
    const std::vector<std::string> actors{"alien_pop_01", "alien_pop_02", "alien_band_01", "alien_band_02", "drummer_01",
                                          "drummer_02", "drummer_03", "moon"};
    const seq::OrganisePlan plan = seq::defaultOrganisePlan({}, actors, actors);
    auto out = seq::applyOrganisePlan({}, actors, plan, 7);
    REQUIRE(out.has_value());
    const seq::TimelineGroups& g = out->groups;
    const auto named = [&](const std::string& name) -> const seq::TrackGroup* {
        for (const auto& [id, group] : g.groups) {
            if (group.name == name) {
                return &group;
            }
        }
        return nullptr;
    };
    REQUIRE(named("Alien") != nullptr);
    REQUIRE(named("Alien pop") != nullptr);
    REQUIRE(named("Alien band") != nullptr);
    REQUIRE(named("Drummer") != nullptr);
    CHECK(named("Moon") == nullptr); // alone: stays at the top level
    CHECK(childIds(*named("Drummer")) == std::vector<std::string>{"drummer_01", "drummer_02", "drummer_03"});
    CHECK(named("Alien")->children.size() == 2);
    for (const auto& [id, group] : g.groups) {
        CHECK(group.byAgent);
    }
    CHECK(g.parentOf(seq::GroupMember::actor("moon")).value_or(std::string{}).empty());
    CHECK(g.validate().has_value());
}

TEST_CASE("Who arranged a group: an owner's change takes it over, an agent's never does", "[timeline-tools]") {
    seq::TimelineGroups agent;
    auto made = seq::createGroup({}, std::vector<std::string>{"a", "b"}, "g1", "Mine", {"", 0},
                                 std::vector{seq::GroupMember::actor("a")});
    REQUIRE(made.has_value());
    agent = seq::stampArrangement({}, *made, seq::Arranger::Agent);
    CHECK(agent.find("g1")->byAgent);
    const json j = agent.toJson();
    CHECK(j["groups"]["g1"]["arrangedBy"] == "agent");
    CHECK(seq::TimelineGroups::fromJson(j)->find("g1")->byAgent);

    // The owner renames it: now it is the owner's, and the field is gone.
    auto renamed = seq::renameGroup(agent, "g1", "Ours");
    const seq::TimelineGroups owned = seq::stampArrangement(agent, *renamed, seq::Arranger::Owner);
    CHECK_FALSE(owned.find("g1")->byAgent);
    CHECK_FALSE(owned.toJson()["groups"]["g1"].contains("arrangedBy"));

    // An agent's edit of an owner's group keeps it the owner's -- and the guardrail refuses it.
    auto again = seq::renameGroup(owned, "g1", "Theirs");
    const seq::TimelineGroups stamped = seq::stampArrangement(owned, *again, seq::Arranger::Agent);
    CHECK_FALSE(stamped.find("g1")->byAgent);
    CHECK(seq::agentEditRefusal(owned, stamped).has_value());

    // An unknown arranger is refused on read.
    json bad = j;
    bad["groups"]["g1"]["arrangedBy"] = "robot";
    CHECK_FALSE(seq::TimelineGroups::fromJson(bad).has_value());
}

TEST_CASE("The guardrail: an owner's group keeps its name, place and members; a new track may join its end",
          "[timeline-tools]") {
    const std::vector<std::string> actors{"a", "b", "c", "d"};
    seq::TimelineGroups owner = *seq::createGroup({}, actors, "g1", "Band", {"", 0},
                                                  std::vector{seq::GroupMember::actor("a"), seq::GroupMember::actor("b")});
    owner = *seq::createGroup(owner, actors, "g2", "Other", {"", 1}, std::vector{seq::GroupMember::actor("c")});
    const auto refused = [&](const Result<seq::TimelineGroups>& next) {
        REQUIRE(next.has_value());
        return seq::agentEditRefusal(owner, seq::stampArrangement(owner, *next, seq::Arranger::Agent)).has_value();
    };
    CHECK(refused(seq::renameGroup(owner, "g1", "X")));
    CHECK(refused(seq::setGroupColor(owner, "g1", 0xff0000u)));
    CHECK(refused(seq::deleteGroup(owner, "g1")));
    CHECK(refused(seq::moveMembers(owner, actors, std::vector{seq::GroupMember::actor("a")}, {"", 99})));       // taken out
    CHECK(refused(seq::moveMembers(owner, actors, std::vector{seq::GroupMember::actor("b")}, {"g1", 0})));      // reordered
    CHECK(refused(seq::moveMembers(owner, actors, std::vector{seq::GroupMember::actor("c")}, {"g1", 2})));      // from another group
    CHECK(refused(seq::moveMembers(owner, actors, std::vector{seq::GroupMember::group("g2")}, {"g1", 2})));     // a group moved in
    CHECK_FALSE(refused(seq::moveMembers(owner, actors, std::vector{seq::GroupMember::actor("d")}, {"g1", 2}))); // a top-level track
    CHECK_FALSE(refused(seq::createGroup(owner, actors, "g3", "New", {"", 0})));                                // a new group beside
}

// ---- the tools -------------------------------------------------------------------------------------------------------

TEST_CASE("timeline tools: each edit is one undo step, read back by list_groups", "[timeline-tools]") {
    Rig rig("edits");
    rig.cast(json::array({actor("a_1"), actor("a_2"), actor("b_1"), actor("c_1")}), as("person"));
    const std::size_t base = rig.edits.history().undoSize();

    const auto made = rig.ok("timeline.create_group", json{{"name", "Pair"}, {"tracks", {"a_1", "a_2"}}}, as("person"));
    const std::string pair = made.result.at("id").get<std::string>();
    CHECK(rig.edits.history().undoSize() == base + 1);
    CHECK(rig.labels().back() == "Group tracks");
    CHECK(childIds(*rig.groups().find(pair)) == std::vector<std::string>{"a_1", "a_2"});
    CHECK_FALSE(rig.groups().find(pair)->byAgent); // the person's

    rig.ok("timeline.create_group", json{{"name", "Outer"}, {"groups", {"Pair"}}}, as("person"));
    const std::string outer = *rig.idOf("Outer");
    CHECK(rig.groups().parentOf(seq::GroupMember::group(pair)) == outer);
    rig.ok("timeline.move", json{{"tracks", {"b_1"}}, {"to", "Pair"}}, as("person"));
    CHECK(childIds(*rig.groups().find(pair)) == std::vector<std::string>{"a_1", "a_2", "b_1"});
    rig.ok("timeline.rename_group", json{{"group", pair}, {"name", "Trio"}}, as("person"));
    CHECK(rig.groups().find(pair)->name == "Trio");
    CHECK(rig.edits.history().undoSize() == base + 4);

    const json listed = rig.ok("timeline.list_groups", json::object(), as("person")).result;
    REQUIRE(listed.at("groups").size() == 2);
    CHECK(listed["groups"][0]["name"] == "Outer");
    CHECK(listed["groups"][1]["name"] == "Trio");
    CHECK(listed["groups"][1]["parent"] == outer);
    CHECK(listed["groups"][1]["trackCount"] == 3);
    CHECK(listed["groups"][1]["arrangedBy"] == "owner");
    CHECK(listed["ungrouped"] == json::array({"c_1"}));

    rig.ok("timeline.fold", json{{"groups", {"Trio"}}, {"folded", true}}, as("person"));
    CHECK(rig.engine.timelineCollapsed() == std::vector<std::string>{pair});
    CHECK(rig.edits.history().undoSize() == base + 4); // view state: no entry
    CHECK(rig.ok("timeline.list_groups", json::object(), as("person")).result["groups"][1]["folded"] == true);

    rig.ok("timeline.delete_group", json{{"group", "Outer"}}, as("person"));
    CHECK(rig.groups().find(outer) == nullptr);
    CHECK(rig.groups().parentOf(seq::GroupMember::group(pair)) == std::string{});
    CHECK(rig.actorsNow().size() == 4); // no track removed

    // Each undo takes back one edit.
    REQUIRE(rig.undo());
    CHECK(rig.groups().find(outer) != nullptr);
    REQUIRE(rig.undo());
    CHECK(rig.groups().find(pair)->name == "Pair");
    REQUIRE(rig.undo());
    CHECK(childIds(*rig.groups().find(pair)) == std::vector<std::string>{"a_1", "a_2"});
}

TEST_CASE("timeline tools: refused cleanly for an unknown group or track, changing nothing", "[timeline-tools]") {
    Rig rig("refused");
    rig.cast(json::array({actor("a_1")}), as("person"));
    const std::size_t base = rig.edits.history().undoSize();
    auto r = rig.call("timeline.create_group", json{{"name", "X"}, {"tracks", {"nope"}}}, as("person"));
    CHECK(code(r) == "NOT_FOUND");
    r = rig.call("timeline.rename_group", json{{"group", "nope"}, {"name", "Y"}}, as("person"));
    CHECK(code(r) == "NOT_FOUND");
    r = rig.call("timeline.create_group", json{{"name", ""}}, as("person"));
    CHECK(code(r) == "INVALID_ARGUMENTS");
    CHECK(rig.groups().empty());
    CHECK(rig.edits.history().undoSize() == base);
}

TEST_CASE("timeline tools: a call is attributed to the role that made it", "[timeline-tools]") {
    Rig rig("attribution");
    rig.cast(json::array({actor("a_1"), actor("a_2")}), as("person"));
    const std::string txn = rig.begin();
    rig.ok("timeline.create_group", json{{"name", "Pair"}, {"tracks", {"a_1", "a_2"}}}, as("engine", txn));
    const json log = rig.ok("transaction.status", json{{"id", txn}}, as("assistant")).result.at("callLog");
    REQUIRE(log.size() == 1);
    CHECK(log[0].at("actor") == json{{"role", "engine"}});
    CHECK(log[0].at("changes")[0].at("target") == "project/timelineGroups");
    rig.commit(txn);
    CHECK(rig.groups().find(*rig.idOf("Pair"))->byAgent); // an agent made it
    CHECK(rig.edits.history().undoEntries().back().command->author == "Claude");
}

TEST_CASE("timeline tools: an agent leaves the owner's groups as they are", "[timeline-tools]") {
    Rig rig("guard");
    rig.cast(json::array({actor("a_1"), actor("a_2"), actor("a_3"), actor("new_1")}), as("person"));
    rig.ok("timeline.create_group", json{{"name", "Band"}, {"tracks", {"a_1", "a_2"}}}, as("person"));
    const std::string band = *rig.idOf("Band");
    const seq::TimelineGroups before = rig.groups();

    for (const auto& [tool, args] : std::vector<std::pair<std::string, json>>{
             {"timeline.rename_group", json{{"group", "Band"}, {"name", "Mine now"}}},
             {"timeline.delete_group", json{{"group", "Band"}}},
             {"timeline.move", json{{"tracks", {"a_1"}}, {"to", ""}}},
             {"timeline.move", json{{"tracks", {"a_2"}}, {"to", "Band"}, {"index", 0}}}}) {
        INFO(tool << " " << args.dump());
        const auto r = rig.call(tool, args, as("engine"));
        CHECK(code(r) == "FAILED_PRECONDITION");
        CHECK(rig.groups() == before);
    }
    // A document.patch cannot get round it.
    json block = before.toJson();
    block["groups"][band]["name"] = "Patched";
    const auto patched = rig.call("document.patch",
                                  json{{"document", "project"}, {"patch", json::array({json{{"op", "add"}, {"path", "/timelineGroups"}, {"value", block}}})}},
                                  as("assistant"));
    CHECK(code(patched) == "FAILED_PRECONDITION");
    CHECK(rig.groups() == before);

    // Folding the owner's group is left alone, not refused.
    const json fold = rig.ok("timeline.fold", json{{"groups", {"Band"}}, {"folded", true}}, as("engine")).result;
    CHECK(fold.at("skipped").size() == 1);
    CHECK(rig.engine.timelineCollapsed().empty());

    // A top-level track may join the end of the owner's group; the group stays the owner's.
    rig.ok("timeline.move", json{{"tracks", {"a_3"}}, {"to", "Band"}}, as("engine"));
    CHECK(childIds(*rig.groups().find(band)) == std::vector<std::string>{"a_1", "a_2", "a_3"});
    CHECK_FALSE(rig.groups().find(band)->byAgent);

    // The person may do any of it.
    rig.ok("timeline.rename_group", json{{"group", "Band"}, {"name", "Renamed"}}, as("person"));
    CHECK(rig.groups().find(band)->name == "Renamed");
}

TEST_CASE("timeline tools: the person's edit of an agent's group makes it the person's", "[timeline-tools]") {
    Rig rig("takeover");
    rig.cast(json::array({actor("a_1"), actor("a_2"), actor("b_1")}), as("person"));
    rig.ok("timeline.create_group", json{{"name", "Pair"}, {"tracks", {"a_1", "a_2"}}}, as("engine"));
    const std::string pair = *rig.idOf("Pair");
    REQUIRE(rig.groups().find(pair)->byAgent);
    rig.ok("timeline.move", json{{"tracks", {"b_1"}}, {"to", "Pair"}}, as("person"));
    CHECK_FALSE(rig.groups().find(pair)->byAgent);
    // From then on the agent may not take a track out of it.
    CHECK(code(rig.call("timeline.move", json{{"tracks", {"b_1"}}, {"to", ""}}, as("engine"))) == "FAILED_PRECONDITION");
}

TEST_CASE("timeline.group_activity reports where a group's tracks are active", "[timeline-tools]") {
    Rig rig("activity");
    rig.cast(json::array({actor("a_1", 2.0, 6.0), actor("a_2", 4.0, 8.0), actor("z_1", 20.0, 30.0)}), as("person"));
    rig.ok("timeline.create_group", json{{"name", "Pair"}, {"tracks", {"a_1", "a_2"}}}, as("person"));
    const json r = rig.ok("timeline.group_activity", json{{"group", "Pair"}}, as("art")).result;
    CHECK(r.at("trackCount") == 2);
    CHECK(r.at("peak") == 2);
    REQUIRE(r.at("spans").size() == 1);
    CHECK(r["spans"][0]["from"].get<double>() <= 2.0);
    CHECK(r["spans"][0]["from"].get<double>() > 1.5);
    CHECK(r["spans"][0]["to"].get<double>() >= 8.0);
    CHECK(r["spans"][0]["to"].get<double>() < 8.5);
    CHECK(r["spans"][0]["active"] == 2);
}

TEST_CASE("timeline.organise is its own undo step, after the request's", "[timeline-tools]") {
    Rig rig("organise");
    rig.cast(json::array({actor("moon")}), as("person"));
    const std::size_t base = rig.edits.history().undoSize();

    const std::string txn = rig.begin();
    rig.addActors({"drummer_01", "drummer_02", "drummer_03"}, as("engine", txn));
    const json out = rig.ok("timeline.organise", json{{"auto", true}}, as("assistant", txn)).result;
    // ADR-3051: with nothing named, the scene's ungrouped routes are placed too.
    std::size_t drummers = 0;
    for (const json& p : out.at("placed")) {
        drummers += p.get<std::string>().starts_with("drummer_") ? 1 : 0;
    }
    CHECK(drummers == 3);
    CHECK(out.at("placed").size() == 3 + out.at("params").get<std::size_t>() + out.at("routes").get<std::size_t>());
    rig.commit(txn);

    REQUIRE(rig.edits.history().undoSize() == base + 2);
    CHECK(rig.labels().back() == seq::kOrganisedLabel);
    CHECK(rig.edits.history().undoEntries().back().command->author == "Claude");
    REQUIRE(rig.idOf("Drummer"));

    // Undo once: the organising goes, the tracks stay.
    REQUIRE(rig.undo());
    CHECK_FALSE(rig.idOf("Drummer"));
    CHECK(rig.actorsNow().size() == 4);
    // Undo again: the request's tracks go.
    REQUIRE(rig.undo());
    CHECK(rig.actorsNow().size() == 1);
}

TEST_CASE("A request that adds tracks and leaves them ungrouped ends with them grouped, as its own step",
          "[timeline-tools]") {
    Rig rig("backstop");
    rig.cast(json::array({actor("a_1"), actor("a_2")}), as("person"));
    rig.ok("timeline.create_group", json{{"name", "Band"}, {"tracks", {"a_1", "a_2"}}}, as("person"));
    const seq::TrackGroup band = *rig.groups().find(*rig.idOf("Band"));
    const std::size_t base = rig.edits.history().undoSize();

    const std::string txn = rig.begin();
    rig.addActors({"walker_01", "walker_02", "walker_03", "lamp"}, as("engine", txn));
    rig.commit(txn);

    REQUIRE(rig.idOf("Walker"));
    const seq::TrackGroup& walkers = *rig.groups().find(*rig.idOf("Walker"));
    CHECK(walkers.byAgent);
    CHECK(childIds(walkers) == std::vector<std::string>{"walker_01", "walker_02", "walker_03"});
    CHECK(rig.groups().parentOf(seq::GroupMember::actor("lamp")).value_or(std::string{}).empty()); // alone: left at the top
    CHECK(*rig.groups().find(*rig.idOf("Band")) == band);                                // the owner's: untouched
    REQUIRE(rig.edits.history().undoSize() == base + 2);
    CHECK(rig.labels().back() == seq::kOrganisedLabel);
    REQUIRE(rig.undo());
    CHECK_FALSE(rig.idOf("Walker"));
    CHECK(rig.actorsNow().size() == 6);
}

TEST_CASE("The person's sink does not organise", "[timeline-tools]") {
    Rig rig("person-sink", false);
    rig.cast(json::array({actor("a_1")}), as("person"));
    const std::string txn = rig.begin();
    rig.addActors({"walker_01", "walker_02"}, as("person", txn));
    rig.commit(txn);
    CHECK(rig.groups().groups.empty());
    CHECK(rig.labels().back() != seq::kOrganisedLabel);
}

TEST_CASE("A new track whose name fits the owner's group joins its end; nothing else of the owner's moves",
          "[timeline-tools]") {
    Rig rig("fit");
    rig.cast(json::array({actor("walker_01"), actor("walker_02"), actor("tree")}), as("person"));
    rig.ok("timeline.create_group", json{{"name", "Walker"}, {"tracks", {"walker_01", "walker_02"}}}, as("person"));
    const std::string owners = *rig.idOf("Walker");
    const std::string txn = rig.begin();
    rig.addActors({"walker_03"}, as("engine", txn));
    rig.commit(txn);
    const seq::TrackGroup& g = *rig.groups().find(owners);
    CHECK(childIds(g) == std::vector<std::string>{"walker_01", "walker_02", "walker_03"});
    CHECK_FALSE(g.byAgent);
    CHECK(rig.groups().groups.size() == 1);
}

// ---- ADR-3001 ----------------------------------------------------------------------------------------------------------

TEST_CASE("timeline.find_tracks finds by id, group and moment, as the panel's Find does", "[timeline-tools]") {
    Rig rig("find");
    rig.cast(json::array({actor("alien_pop_01", 0.0, 4.0), actor("alien_pop_02", 10.0, 14.0), actor("lamp", 20.0, 30.0)}),
             as("person"));
    rig.ok("timeline.create_group", json{{"name", "Chorus"}, {"tracks", {"alien_pop_01", "alien_pop_02"}}}, as("person"));
    json r = rig.ok("timeline.find_tracks", json{{"text", "chorus"}}, as("art")).result;
    CHECK(r.at("count") == 2);
    CHECK(r["tracks"][0]["track"] == "alien_pop_01");
    CHECK(r["tracks"][0]["groups"] == json::array({"Chorus"}));
    // ADR-3050: the scene's routes are tracks too, and a route acts at every moment; count the actors.
    const auto actorsIn = [](const json& found) {
        std::vector<std::string> ids;
        for (const json& t : found.at("tracks")) {
            if (t.at("kind") == "actor") {
                ids.push_back(t.at("track").get<std::string>());
            }
        }
        return ids;
    };
    r = rig.ok("timeline.find_tracks", json{{"activeAt", 12.0}}, as("art")).result;
    CHECK(actorsIn(r) == std::vector<std::string>{"alien_pop_02"});
    r = rig.ok("timeline.find_tracks", json::object(), as("art")).result;
    CHECK(actorsIn(r).size() == 3);
    const json listed = rig.ok("timeline.list_groups", json::object(), as("art")).result;
    CHECK(r.at("count") == 3 + listed.at("params").get<std::size_t>() + listed.at("routes").get<std::size_t>());
    CHECK(code(rig.call("timeline.find_tracks", json{{"clipsFrom", 1.0}}, as("art"))) == "INVALID_ARGUMENTS");
}

TEST_CASE("timeline.organise takes a group's tracks from a search", "[timeline-tools]") {
    Rig rig("match");
    rig.cast(json::array({actor("alien_pop_01"), actor("alien_pop_02"), actor("lamp")}), as("person"));
    const json out = rig.ok("timeline.organise",
                            json{{"groups", json::array({json{{"name", "Singers"}, {"match", "alien pop"}}})}},
                            as("engine"))
                         .result;
    CHECK(out.at("placed").size() == 2);
    REQUIRE(rig.idOf("Singers"));
    CHECK(childIds(*rig.groups().find(*rig.idOf("Singers"))) == std::vector<std::string>{"alien_pop_01", "alien_pop_02"});
}

// ---- ADR-3011/3013: colours and locks --------------------------------------------------------------------------------

TEST_CASE("timeline.color_group is one undo step; create_group takes a colour; list_groups shows colour and lock",
          "[timeline-tools][timeline-layout]") {
    Rig rig("colour");
    rig.cast(json::array({actor("a_1"), actor("a_2"), actor("b_1")}), as("person"));
    const auto made =
        rig.ok("timeline.create_group", json{{"name", "Pair"}, {"tracks", {"a_1", "a_2"}}, {"color", "teal"}}, as("person"));
    const std::string pair = made.result.at("id").get<std::string>();
    CHECK(rig.groups().find(pair)->color == seq::kGroupPalette[5]);
    const std::size_t base = rig.edits.history().undoSize();

    rig.ok("timeline.color_group", json{{"group", "Pair"}, {"color", "#123456"}}, as("person"));
    CHECK(rig.groups().find(pair)->color == 0x123456u);
    CHECK(rig.edits.history().undoSize() == base + 1);
    rig.ok("timeline.color_group", json{{"group", "Pair"}, {"color", "none"}}, as("person"));
    CHECK_FALSE(rig.groups().find(pair)->color.has_value());
    CHECK(code(rig.call("timeline.color_group", json{{"group", "Pair"}, {"color", "plaid"}}, as("person"))) ==
          "INVALID_ARGUMENTS");
    CHECK(rig.edits.history().undoSize() == base + 2);
    REQUIRE(rig.undo());
    CHECK(rig.groups().find(pair)->color == 0x123456u);

    // A lock (the person's, through the panel or a patch) shows in the listing.
    auto locked = seq::setGroupLocked(rig.groups(), pair, true);
    REQUIRE(locked.has_value());
    rig.ok("document.patch",
           json{{"document", "project"},
                {"patch", json::array({json{{"op", "add"}, {"path", "/timelineGroups"}, {"value", locked->toJson()}}})}},
           as("person"));
    const json listed = rig.ok("timeline.list_groups", json::object(), as("person")).result;
    CHECK(listed["groups"][0]["color"] == "#123456");
    CHECK(listed["groups"][0]["locked"] == true);
}

TEST_CASE("An agent colours its own groups, not the owner's, and adds nothing to a locked group", "[timeline-tools][timeline-layout]") {
    Rig rig("colour-guard");
    rig.cast(json::array({actor("a_1"), actor("a_2"), actor("new_1")}), as("person"));
    rig.ok("timeline.create_group", json{{"name", "Band"}, {"tracks", {"a_1"}}}, as("person"));
    const std::string txn = rig.begin();
    rig.ok("timeline.create_group", json{{"name", "Mine"}, {"tracks", {"a_2"}}}, as("engine", txn));
    rig.ok("timeline.color_group", json{{"group", "Mine"}, {"color", "rose"}}, as("engine", txn));
    CHECK(rig.groups().find(*rig.idOf("Mine"))->color == seq::kGroupPalette[6]);
    const json log = rig.ok("transaction.status", json{{"id", txn}}, as("assistant")).result.at("callLog");
    CHECK(log.back().at("actor") == json{{"role", "engine"}});
    const seq::TimelineGroups before = rig.groups();
    CHECK(code(rig.call("timeline.color_group", json{{"group", "Band"}, {"color", "rose"}}, as("engine", txn))) ==
          "FAILED_PRECONDITION");
    CHECK(rig.groups() == before);
    rig.commit(txn);

    // The owner locks Band: a new track may no longer join it, even at its end.
    auto locked = seq::setGroupLocked(rig.groups(), *rig.idOf("Band"), true);
    REQUIRE(locked.has_value());
    rig.ok("document.patch",
           json{{"document", "project"},
                {"patch", json::array({json{{"op", "add"}, {"path", "/timelineGroups"}, {"value", locked->toJson()}}})}},
           as("person"));
    const seq::TimelineGroups lockedNow = rig.groups();
    CHECK(code(rig.call("timeline.move", json{{"tracks", {"new_1"}}, {"to", "Band"}}, as("engine"))) ==
          "FAILED_PRECONDITION");
    CHECK(rig.groups() == lockedNow);
}

TEST_CASE("Undo and redo walk every timeline edit back and forth exactly, and never move the tracks' content",
          "[timeline-tools][timeline-hardening][undo]") {
    // ADR-3020: one long session through every kind of group edit, the person's and the assistant's, snapshotting the
    // organisation and the sequence after each. Undoing all of them passes back through every snapshot in reverse;
    // redoing them passes forward through the same ones. A fold and a track height are view state, so neither is a step.
    Rig rig("sweep");
    rig.cast(json::array({actor("dancer_1"), actor("dancer_2"), actor("walker_1"), actor("walker_2"), actor("lamp")}),
             as("person"));
    const json sequence = rig.ok("document.get", json{{"document", "project"}}, as("person")).result["content"]["sequence"];
    struct Snap {
        json groups;
        json sequence;
        bool operator==(const Snap&) const = default;
    };
    auto snap = [&] {
        return Snap{rig.groups().toJson(),
                    rig.ok("document.get", json{{"document", "project"}}, as("person")).result["content"]["sequence"]};
    };
    std::vector<Snap> states{snap()};
    const std::size_t base = rig.edits.history().undoSize();
    auto step = [&](const std::string& tool, const json& args, const api::CallOptions& o) {
        rig.ok(tool, args, o);
        states.push_back(snap());
        REQUIRE(rig.edits.history().undoSize() == base + states.size() - 1);
    };

    step("timeline.create_group", json{{"name", "Dancers"}, {"tracks", {"dancer_1", "dancer_2"}}, {"color", "blue"}}, as("person"));
    step("timeline.create_group", json{{"name", "Walkers"}, {"tracks", {"walker_1"}}}, as("person"));
    step("timeline.move", json{{"tracks", {"walker_2"}}, {"to", "Walkers"}}, as("person"));
    step("timeline.create_group", json{{"name", "Cast"}, {"groups", {"Dancers", "Walkers"}}}, as("person"));
    step("timeline.rename_group", json{{"group", "Walkers"}, {"name", "Movers"}}, as("person"));
    step("timeline.color_group", json{{"group", "Movers"}, {"color", "teal"}}, as("person"));
    const std::string cast = *rig.idOf("Cast");
    step("document.patch",
         json{{"document", "project"},
              {"patch", json::array({json{{"op", "add"}, {"path", "/timelineGroups/groups/" + cast + "/locked"}, {"value", true}}})}},
         as("person"));
    // View state between edits: no step, and the walk below passes it by.
    rig.ok("timeline.fold", json{{"groups", {"Movers"}}, {"folded", true}}, as("person"));
    CHECK(rig.edits.history().undoSize() == base + states.size() - 1);
    // The assistant's request: a track of its own, which it groups, then the organising pass (its own step).
    const std::string txn = rig.begin();
    rig.addActors({"drone_1", "drone_2"}, as("engine", txn));
    rig.commit(txn);
    REQUIRE(rig.idOf("Drone").has_value()); // organised into a group of its own
    // The request and the organising pass are two steps; snapshot between them by undoing one and redoing it.
    REQUIRE(rig.edits.history().undoSize() == base + states.size() + 1);
    REQUIRE(rig.undo());
    states.push_back(snap());
    REQUIRE(rig.edits.execute(app::EditAction::Redo, rig.engine));
    states.push_back(snap());
    CHECK(states.back().groups != states[states.size() - 2].groups);
    step("timeline.delete_group", json{{"group", "Dancers"}}, as("person"));

    const std::size_t n = states.size();
    REQUIRE(rig.edits.history().undoSize() == base + n - 1);
    for (std::size_t i = n - 1; i-- > 0;) {
        REQUIRE(rig.undo());
        INFO("undone to state " << i);
        CHECK(snap() == states[i]);
    }
    for (std::size_t i = 1; i < n; ++i) {
        REQUIRE(rig.edits.execute(app::EditAction::Redo, rig.engine));
        INFO("redone to state " << i);
        CHECK(snap() == states[i]);
    }
    // Through all of it the person's tracks kept what they play; only the assistant's two were added.
    json actors = states.back().sequence["actors"];
    actors.erase(std::remove_if(actors.begin(), actors.end(),
                                [](const json& a) { return a["id"].get<std::string>().starts_with("drone_"); }),
                 actors.end());
    CHECK(actors == sequence["actors"]);
}

// ---- ADR-3050/3051: parameter tracks and routes ---------------------------------------------------------------------

namespace {

// Adds authored parameter tracks (two keys each, at the current value) and routes, as `o`, through the tools a role uses.
void addItems(Rig& rig, const std::vector<std::string>& tracks, const std::vector<std::pair<std::string, std::string>>& routes,
              const api::CallOptions& o) {
    const bool person = o.actor && o.actor->role == "person" && !o.transaction;
    if (person) {
        rig.sink->setOrganise(false);
    }
    for (const std::string& t : tracks) {
        rig.ok("sequencer.add_keyframe", json{{"target", t}, {"time", 0.0}}, o);
        rig.ok("sequencer.add_keyframe", json{{"target", t}, {"time", 2.0}}, o);
    }
    for (const auto& [source, target] : routes) {
        rig.ok("modulation.create", json{{"source", source}, {"target", target}, {"amount", 0.5}}, o);
    }
    if (person) {
        rig.sink->setOrganise(rig.organising);
    }
}

std::vector<std::string> foundOfKind(const json& found, const std::string& kind) {
    std::vector<std::string> out;
    for (const json& t : found.at("tracks")) {
        if (t.at("kind") == kind) {
            out.push_back(t.at("track").get<std::string>());
        }
    }
    return out;
}

} // namespace

TEST_CASE("timeline tools: parameter tracks and routes are found, grouped and moved by key, one undo step each",
          "[timeline-tools][timeline-items]") {
    Rig rig("items");
    rig.cast(json::array({actor("lamp_1")}), as("person"));
    addItems(rig, {"root/scale", "camera/fov"}, {{"audio.mid", "camera/roll"}, {"audio.mid", "camera/roll"}}, as("person"));
    const std::size_t base = rig.edits.history().undoSize();

    // Found by target and by source, each with its key.
    json r = rig.ok("timeline.find_tracks", json{{"text", "camera/roll"}}, as("art")).result;
    CHECK(foundOfKind(r, "route") == std::vector<std::string>{"audio.mid>camera/roll", "audio.mid>camera/roll~2"});
    r = rig.ok("timeline.find_tracks", json{{"text", "fov"}}, as("art")).result;
    CHECK(foundOfKind(r, "param") == std::vector<std::string>{"camera/fov"});

    // Grouped with an actor, as one step.
    const auto made = rig.ok("timeline.create_group",
                             json{{"name", "Lamp"},
                                  {"tracks", {"lamp_1"}},
                                  {"params", {"root/scale"}},
                                  {"routes", {"audio.mid>camera/roll~2"}}},
                             as("person"));
    const std::string lamp = made.result.at("id").get<std::string>();
    CHECK(rig.edits.history().undoSize() == base + 1);
    CHECK(rig.groups().find(lamp)->children ==
          std::vector<seq::GroupMember>{seq::GroupMember::actor("lamp_1"), seq::GroupMember::param("root/scale"),
                                        seq::GroupMember::route("audio.mid>camera/roll~2")});
    json listed = rig.ok("timeline.list_groups", json::object(), as("person")).result;
    CHECK(listed["groups"][0]["trackCount"] == 3);
    CHECK(listed["groups"][0]["members"][1] == json{{"param", "root/scale"}});
    CHECK(listed.at("ungroupedParams").get<std::size_t>() + 1 == listed.at("params").get<std::size_t>());
    CHECK(listed.at("ungroupedRoutes").get<std::size_t>() + 1 == listed.at("routes").get<std::size_t>());

    // Moved in and out by key; a key that names nothing is refused and changes nothing.
    rig.ok("timeline.move", json{{"params", {"camera/fov"}}, {"to", "Lamp"}}, as("person"));
    CHECK(rig.groups().find(lamp)->children.size() == 4);
    CHECK(rig.edits.history().undoSize() == base + 2);
    CHECK(code(rig.call("timeline.move", json{{"routes", {"nope>x"}}, {"to", "Lamp"}}, as("person"))) == "NOT_FOUND");
    CHECK(rig.edits.history().undoSize() == base + 2);
    // The search finds them by their group now.
    r = rig.ok("timeline.find_tracks", json{{"text", "lamp"}}, as("art")).result;
    CHECK(r.at("count") == 4);

    REQUIRE(rig.undo());
    CHECK(rig.groups().find(lamp)->children.size() == 3);
}

TEST_CASE("Removing a route takes it out of its group, in the same undo step", "[timeline-tools][timeline-items]") {
    Rig rig("routegone");
    rig.cast(json::array({actor("lamp_1")}), as("person"));
    const std::string key = "audio.mid>camera/roll";
    addItems(rig, {}, {{"audio.mid", "camera/roll"}, {"audio.bass", "camera/roll"}, {"audio.mid", "camera/roll"}, {"audio.mid", "camera/roll"}},
             as("person"));
    // Of the three routes with one key the first is in no group, the second and third are, beside another route.
    rig.ok("timeline.create_group",
           json{{"name", "Lamp"}, {"tracks", {"lamp_1"}}, {"routes", {key + "~2", "audio.bass>camera/roll", key + "~3"}}}, as("person"));
    const std::string lamp = rig.idOf("Lamp").value();
    const auto members = [&] { return childIds(*rig.groups().find(lamp)); };
    using Ids = std::vector<std::string>;
    const Ids whole{"lamp_1", key + "~2", "audio.bass>camera/roll", key + "~3"};
    REQUIRE(members() == whole);

    // The routes this test made come last.
    auto& routes = rig.engine.modulator().routes();
    const std::size_t count = routes.size();
    const std::size_t first = count - 4;
    REQUIRE(routes[first].source == "audio.mid");
    const std::size_t base = rig.edits.history().undoSize();

    SECTION("the one the group names") {
        rig.ok("modulation.remove", json{{"index", first + 2}}, as("person")); // `~2`
        CHECK(members() == Ids{"lamp_1", "audio.bass>camera/roll", key + "~2"});
    }
    SECTION("one before it with the same key: the group goes on naming the routes it had") {
        rig.ok("modulation.remove", json{{"index", first}}, as("person"));
        CHECK(members() == Ids{"lamp_1", key, "audio.bass>camera/roll", key + "~2"});
    }
    SECTION("an agent takes one out of the person's group, which stays the person's") {
        rig.ok("modulation.remove", json{{"index", first + 1}}, as("art"));
        CHECK(members() == Ids{"lamp_1", key + "~2", key + "~3"});
        CHECK_FALSE(rig.groups().find(lamp)->byAgent);
    }
    CHECK(rig.edits.history().undoSize() == base + 1);
    CHECK(rig.engine.modulator().routes().size() == count - 1);
    REQUIRE(rig.undo());
    CHECK(members() == whole);
    CHECK(rig.engine.modulator().routes().size() == count);
    REQUIRE(rig.edits.execute(app::EditAction::Redo, rig.engine));
    CHECK(rig.engine.modulator().routes().size() == count - 1);
    CHECK(members() != whole);
}

TEST_CASE("The organising pass groups the parameter tracks and routes a request added, folded, as its own step",
          "[timeline-tools][timeline-items]") {
    Rig rig("itemsorganise");
    rig.cast(json::array({actor("moon")}), as("person"));
    const json before = rig.ok("timeline.list_groups", json::object(), as("person")).result;
    const std::size_t base = rig.edits.history().undoSize();

    const std::string txn = rig.begin();
    addItems(rig, {"camera/fov", "camera/roll", "root/scale"},
             {{"audio.bass", "camera/fov"}, {"audio.bass", "camera/roll"}, {"audio.treble", "camera/fov"}}, as("engine", txn));
    rig.commit(txn);

    // The request's edit, then the organising pass as an entry of its own.
    REQUIRE(rig.edits.history().undoSize() == base + 2);
    CHECK(rig.labels().back() == seq::kOrganisedLabel);
    const auto params = rig.idOf("Parameters");
    const auto routes = rig.idOf("Routes");
    REQUIRE(params);
    REQUIRE(routes);
    CHECK(rig.groups().find(*params)->byAgent);
    const auto camera = rig.idOf("Camera");
    REQUIRE(camera);
    CHECK(rig.groups().parentOf(seq::GroupMember::group(*camera)) == *params);
    CHECK(childIds(*rig.groups().find(*camera)) == std::vector<std::string>{"camera/fov", "camera/roll"});
    REQUIRE(rig.idOf("Root"));
    CHECK(childIds(*rig.groups().find(*rig.idOf("Root"))) == std::vector<std::string>{"root/scale"});
    const auto bass = rig.idOf("Bass");
    REQUIRE(bass);
    CHECK(rig.groups().parentOf(seq::GroupMember::group(*bass)) == *routes);
    CHECK(childIds(*rig.groups().find(*bass)) == std::vector<std::string>{"audio.bass>camera/fov", "audio.bass>camera/roll"});
    // The treble route is alone in its family: it sits in Routes itself.
    CHECK(rig.groups().parentOf(seq::GroupMember::route("audio.treble>camera/fov")) == *routes);
    // The two new top groups start folded; the scene's own routes, there before the request, are left alone.
    const auto& folded = rig.engine.timelineCollapsed();
    CHECK(std::find(folded.begin(), folded.end(), *params) != folded.end());
    CHECK(std::find(folded.begin(), folded.end(), *routes) != folded.end());
    const json after = rig.ok("timeline.list_groups", json::object(), as("person")).result;
    CHECK(after.at("ungroupedRoutes") == before.at("ungroupedRoutes"));
    CHECK(after.at("ungroupedParams") == before.at("ungroupedParams"));

    // Undo once: the organising goes, the tracks and routes stay.
    REQUIRE(rig.undo());
    CHECK_FALSE(rig.idOf("Parameters"));
    CHECK(rig.ok("timeline.list_groups", json::object(), as("person")).result.at("routes") == after.at("routes"));
}

TEST_CASE("An agent never moves a parameter track or route out of the owner's group", "[timeline-tools][timeline-items]") {
    Rig rig("itemsguard");
    rig.cast(json::array({actor("lamp_1")}), as("person"));
    addItems(rig, {"camera/fov"}, {{"audio.mid", "camera/fov"}}, as("person"));
    rig.ok("timeline.create_group", json{{"name", "Mine"}, {"params", {"camera/fov"}}}, as("person"));
    const std::string txn = rig.begin();
    auto r = rig.call("timeline.move", json{{"params", {"camera/fov"}}, {"to", ""}}, as("engine", txn));
    CHECK(code(r) == "FAILED_PRECONDITION");
    // A route in no group may join the owner's group at its end.
    rig.ok("timeline.move", json{{"routes", {"audio.mid>camera/fov"}}, {"to", "Mine"}}, as("engine", txn));
    // The organising pass leaves the owner's members where they are.
    const json out = rig.ok("timeline.organise", json{{"auto", true}, {"params", {"camera/fov"}}}, as("engine", txn)).result;
    CHECK(out.at("placed").empty());
    rig.commit(txn);
    CHECK(childIds(*rig.groups().find(*rig.idOf("Mine"))) ==
          std::vector<std::string>{"camera/fov", "audio.mid>camera/fov"});
}
