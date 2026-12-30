// ADR-3420: an agent can read what it asked for, however big the project. Everything here goes the way an agent's call
// goes: over an MCP connection, so what is measured is what the agent receives.

#include "ai/agent_roles.hpp"
#include "ai/tool_api.hpp"
#include "api/answer_parts.hpp"
#include "api/describe.hpp"
#include "api/job_answer.hpp"
#include "api/jobs.hpp"
#include "api/jsonrpc_server.hpp"
#include "api/mcp_shaper.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <poll.h>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

constexpr int kSignals = 230, kRoutes = 600, kGroups = 35, kLayers = 30, kInputs = 20;

// One agent's connection to a session this thread pumps.
class Agent {
public:
    Agent(api::Session& session, std::string role = {}, std::function<bool(std::string_view)> offered = {})
        : session_(session), names_(api::toolCatalogue(session.tools()).at("tools")) {
        int in[2];
        int out[2];
        REQUIRE(::pipe(in) == 0);
        REQUIRE(::pipe(out) == 0);
        serverIn_ = in[0];
        toServer_ = in[1];
        fromServer_ = out[0];
        serverOut_ = out[1];
        api::ProtocolServerOptions o;
        o.protocol = api::ServeProtocol::Mcp;
        o.closeSessionAtEnd = false;
        o.forwardLog = false;
        o.jobNotifications = false;
        o.identifyClient = false;
        o.role = std::move(role);
        o.offered = std::move(offered);
        server_ = std::make_unique<api::ProtocolServer>(session, serverIn_, serverOut_, std::move(o));
        server_->start();
        (void)request("initialize", json{{"protocolVersion", api::kMcpProtocolRevision},
                                         {"capabilities", json::object()},
                                         {"clientInfo", {{"name", "agent"}, {"version", "1"}}}});
    }
    ~Agent() {
        ::close(toServer_);
        server_->join();
        server_.reset();
        ::close(serverIn_);
        ::close(serverOut_);
        ::close(fromServer_);
    }
    Agent(const Agent&) = delete;
    Agent& operator=(const Agent&) = delete;

    // The envelope the agent reads. `characters` is its size as sent.
    json call(const std::string& tool, const json& args = json::object()) {
        const auto name = names_.mcpNameFor(tool);
        INFO(tool);
        REQUIRE(name.has_value());
        const json reply = request("tools/call", json{{"name", *name}, {"arguments", args}});
        INFO(reply.dump().substr(0, 600));
        REQUIRE(reply.contains("result"));
        const json envelope = reply.at("result").at("structuredContent");
        characters = envelope.dump().size();
        return envelope;
    }
    std::size_t characters = 0;

private:
    json request(const std::string& method, json params) {
        const int id = ++last_;
        const std::string line = json{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", std::move(params)}}.dump() + "\n";
        REQUIRE(::write(toServer_, line.data(), line.size()) == static_cast<ssize_t>(line.size()));
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{60};
        while (true) {
            session_.pump();
            if (const auto nl = buffer_.find('\n'); nl != std::string::npos) {
                const json m = json::parse(buffer_.substr(0, nl), nullptr, false);
                buffer_.erase(0, nl + 1);
                REQUIRE_FALSE(m.is_discarded());
                if (m.value("id", -1) == id) {
                    return m;
                }
                continue;
            }
            REQUIRE(std::chrono::steady_clock::now() < deadline);
            pollfd p{fromServer_, POLLIN, 0};
            if (::poll(&p, 1, 1) > 0) {
                char chunk[65536];
                const ssize_t n = ::read(fromServer_, chunk, sizeof chunk);
                REQUIRE(n > 0);
                buffer_.append(chunk, static_cast<std::size_t>(n));
            }
        }
    }

    api::Session& session_;
    api::McpNameTable names_;
    int serverIn_ = -1, serverOut_ = -1, toServer_ = -1, fromServer_ = -1;
    std::string buffer_;
    std::unique_ptr<api::ProtocolServer> server_;
    int last_ = 0;
};

bool tooLarge(const json& envelope) {
    return std::ranges::any_of(envelope.at("warnings"),
                               [](const json& w) { return w.is_object() && w.value("code", "") == "ANSWER_TOO_LARGE"; });
}

json lastTooLarge(const json& envelope) {
    for (const json& w : envelope.at("warnings")) {
        if (w.is_object() && w.value("code", "") == "ANSWER_TOO_LARGE") {
            return w;
        }
    }
    return nullptr;
}

// A big live project, all of it made up: 230 signals of its own, 30 shader layers with 20 inputs each, 600 routes and 35
// groups that hold them.
struct BigProject {
    fs::path root;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> session;
    json plan = json::array(); // the groups, as timeline.organise takes them

    BigProject() {
        root = fs::weakly_canonical(fs::temp_directory_path()) / ("avgen_readable_" + std::to_string(::getpid()));
        fs::remove_all(root);
        fs::create_directories(root / "p" / "shaders");
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "big", "1"};
        o.permissions.readRoots = {root};
        o.permissions.writeRoots = {root};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        session = std::move(*made);
        session->pump();
        ok("project.create", json{{"path", (root / "p" / "p.json").string()}, {"scene", "empty"}});
        while (ok("modulation.list", json::object()).at("total") != 0) { // a new project's own routes
            ok("modulation.remove", json{{"index", 0}});
        }
        json layers = json::array();
        for (int l = 0; l < kLayers; ++l) {
            json inputs = json::array();
            for (int i = 0; i < kInputs; ++i) {
                inputs.push_back({{"NAME", fmt::format("control_{:02}", i)}, {"LABEL", fmt::format("How far control {} goes", i)},
                                  {"TYPE", "float"}, {"DEFAULT", 0.5}, {"MIN", 0.0}, {"MAX", 1.0}});
            }
            const std::string file = fmt::format("shaders/pattern_layer_{:02}.wgsl", l);
            std::ofstream(root / "p" / file)
                << "/*" << json{{"DESCRIPTION", "A made-up pattern that fills the frame behind everything else."}, {"INPUTS", inputs}}.dump()
                << "*/\nfn mainImage(uv: vec2<f32>, fragCoord: vec2<f32>) -> vec4<f32> {\n    return vec4<f32>(uv, inputs.control_00, 1.0);\n}\n";
            layers.push_back({{"path", file}, {"name", fmt::format("pattern_layer_{:02}", l)}, {"stage", "background"}, {"enabled", true}});
        }
        const auto applied = engine.applyProjectBlocks({{"shaders", layers}});
        INFO((applied ? std::string() : applied.error().message));
        REQUIRE(applied.has_value());
        std::vector<std::string> signals;
        for (int s = 0; s < kSignals; ++s) {
            const json r = ok("signal.create_source", json{{"kind", "lfo"}, {"name", fmt::format("slow_wave_{:03}", s)}});
            signals.push_back(r.at("outputs").at(0).get<std::string>());
        }
        json routes = json::array();
        std::vector<std::string> keys;
        for (int r = 0; r < kRoutes; ++r) {
            const std::string target = fmt::format("shader/pattern_layer_{:02}/control_{:02}", r / kInputs, r % kInputs);
            routes.push_back({{"source", signals[static_cast<std::size_t>(r % kSignals)]}, {"target", target}, {"amount", 0.25}});
            keys.push_back(signals[static_cast<std::size_t>(r % kSignals)] + ">" + target);
        }
        for (std::size_t at = 0; at < routes.size(); at += 200) {
            ok("modulation.create_many", json{{"routes", json(std::vector<json>(routes.begin() + static_cast<std::ptrdiff_t>(at),
                                                                                routes.begin() + static_cast<std::ptrdiff_t>(std::min(at + 200, routes.size()))))}});
        }
        for (int g = 0; g < kGroups; ++g) {
            json mine = json::array();
            for (std::size_t k = static_cast<std::size_t>(g); k < keys.size(); k += kGroups) {
                mine.push_back(keys[k]);
            }
            plan.push_back({{"name", fmt::format("Pattern family {:02}", g)}, {"routes", mine}});
        }
    }
    ~BigProject() {
        session.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    json ok(const std::string& tool, const json& args) {
        const api::CallResult r = session->call(tool, args);
        INFO(tool << " " << (r.error ? r.error->message : ""));
        REQUIRE(r.success);
        return r.result;
    }

    // A finished job with this result, as the renderer leaves one.
    std::string job(const std::string& tool, const std::string& kind, json result, json outputs) {
        api::JobTable& t = session->jobs();
        const std::string id = t.create(tool, kind, json{{"start", 0.0}, {"end", 150.0}, {"fps", 24.0}}, "");
        t.update(id, [&](api::JobRecord& r) {
            r.state = api::JobState::Succeeded;
            r.phase = "succeeded";
            r.progress = 1.0;
            r.framesDone = r.framesTotal = 3600;
            r.result = std::move(result);
            r.outputs = std::move(outputs);
        });
        return id;
    }
    // A film of 3,600 pictures.
    std::string longSequence() {
        json files = json::array();
        json hashes = json::array();
        for (int f = 0; f < 3600; ++f) {
            files.push_back({{"path", (root / "p" / "renders" / fmt::format("frame_{:06}.png", f)).string()}, {"frame", f},
                             {"bytes", 200000 + f}, {"sha256", std::string(64, 'a')}});
            hashes.push_back(fmt::format("{:016x}", f));
        }
        return job("render.start", "sequence",
                   json{{"kind", "sequence"}, {"frames", 3600}, {"framesWritten", 3600}, {"frameHashes", hashes}, {"outputs", files},
                        {"sequenceHash", "00ff"}, {"size", {{"width", 960}, {"height", 540}}}, {"gpuErrors", json::array()},
                        {"warnings", json::array({"the light flashes: 40 percent of the picture, 5 times a second"})}},
                   files);
    }
    // A long rehearsal that found a lot wrong.
    std::string longRehearsal() {
        json values = json::object();
        for (int r = 0; r < kRoutes; ++r) {
            values[fmt::format("shader/pattern_layer_{:02}/control_{:02}", r / kInputs, r % kInputs)] = 0.001 * r;
        }
        std::vector<int> dead;
        for (int n = 21; n < 61; ++n) {
            dead.push_back(n);
        }
        json weak = json::array();
        for (int n = 61; n < 69; ++n) {
            weak.push_back({{"note", n}, {"percent", 1}});
        }
        json rows = json::array();
        for (int n = 0; n < 900; ++n) {
            rows.push_back({{"note", 21 + n % 88}, {"velocity", 100}, {"at", n * 0.4}, {"firstResponseMs", 17}, {"percent", 40},
                            {"changed", "12 target(s)"}});
        }
        json hashes = json::array();
        for (int f = 0; f < 900; ++f) {
            hashes.push_back(fmt::format("{:016x}", f));
        }
        json report{{"played", {{"notes", 900}, {"seconds", 360.0}}},
                    {"judged", 600},
                    {"keys", {{"mapped", 88}, {"tested", 88}, {"dead", {{"count", 40}, {"notes", dead}}},
                              {"weak", {{"count", 12}, {"worst", weak}}}, {"sameAsNeighbour", {{"count", 0}, {"pairs", json::array()}}},
                              {"silentSecondKey", {{"tried", 12}, {"count", 0}, {"pairs", json::array()}}}}},
                    {"details", {{"routes", json::array()}, {"notes", rows}}},
                    {"neverMoved", {{"count", 9}, {"targets", json::array({"shader/pattern_layer_00/control_00"})}}},
                    {"loudest", {{"at", 12.5}, {"values", values}}},
                    {"notJudged", json::array({"how real hardware feels"})}};
        const json picture = json::array({{{"path", (root / "p" / "rehearsal.png").string()}, {"bytes", 4}, {"sha256", std::string(64, 'b')}}});
        return job("rehearsal.run", "sequence",
                   json{{"kind", "sequence"}, {"frames", 900}, {"frameHashes", hashes}, {"rehearsal", report}, {"outputs", picture},
                        {"gpuErrors", json::array()}, {"warnings", json::array()}},
                   picture);
    }
};

} // namespace

TEST_CASE("In a big project every list and every job answers an agent within one reply, with its verdict",
          "[ai][tools][answers][readable]") {
    BigProject big;
    const std::string film = big.longSequence();
    const std::string rehearsal = big.longRehearsal();
    Agent agent(*big.session);
    std::string sizes;
    const auto readable = [&](const std::string& tool, const json& args = json::object()) {
        json e = agent.call(tool, args);
        sizes += fmt::format("{} {}: {} characters{}\n", tool, args.dump().substr(0, 60), agent.characters, tooLarge(e) ? ", CUT" : "");
        UNSCOPED_INFO(sizes);
        CHECK(e.at("success") == true);
        CHECK_FALSE(tooLarge(e));
        CHECK_FALSE(e.at("result").is_null());
        CHECK(agent.characters <= api::kMcpAnswerBudgetChars);
        return e;
    };
    (void)readable("timeline.organise", json{{"groups", big.plan}});
    (void)readable("timeline.list_groups");
    (void)readable("timeline.find_tracks");
    (void)readable("shader.list");
    (void)readable("signal.list");
    (void)readable("signal.list", json{{"limit", 200}});
    (void)readable("modulation.list");
    (void)readable("job.list");
    for (const std::string& id : {film, rehearsal}) {
        for (const char* tool : {"job.wait", "job.status"}) {
            const json e = readable(tool, json{{"id", id}});
            if (e.at("result").is_object()) {
                CHECK(e.at("result").at("state") == "succeeded");
                CHECK(e.at("result").contains("verdict"));
            }
        }
    }
}

TEST_CASE("Every read an agent can make with no arguments fits one reply in a big project", "[ai][tools][answers][readable][sweep]") {
    BigProject big;
    big.ok("timeline.organise", json{{"groups", big.plan}});
    (void)big.longSequence();
    (void)big.longRehearsal();
    Agent agent(*big.session);
    std::vector<std::string> over;
    for (const ai::Tool* tool : big.session->tools().all()) {
        const ai::ToolDefinition& d = tool->definition;
        const auto& a = d.annotations;
        if (!a.readOnly || a.expensive || (a.executionClass && *a.executionClass != ai::ExecutionClass::Read) ||
            !d.inputSchema.value("required", json::array()).empty()) {
            continue;
        }
        const json e = agent.call(d.name);
        CHECK(agent.characters <= api::kMcpAnswerBudgetChars);
        if (tooLarge(e)) {
            over.push_back(d.name + ": " + lastTooLarge(e).at("message").get<std::string>().substr(0, 60));
        }
    }
    INFO(json(over).dump(1));
    CHECK(over.empty());
}

TEST_CASE("Pages of a list hold every row once, and a row's details are there on request", "[ai][tools][answers][readable]") {
    BigProject big;
    Agent agent(*big.session);
    const auto pages = [&](const std::string& tool, const char* list, json args, const char* offset = "offset", const char* next = "nextOffset") {
        std::vector<json> all;
        for (int page = 0; page < 60; ++page) {
            const json e = agent.call(tool, args);
            REQUIRE(e.at("success") == true);
            CHECK_FALSE(tooLarge(e));
            const json& r = e.at("result");
            all.insert(all.end(), r.at(list).begin(), r.at(list).end());
            if (r.at(next).is_null()) {
                return all;
            }
            args[offset] = r.at(next);
        }
        FAIL("the pages of " << tool << " never end");
        return all;
    };

    const std::vector<json> routes = pages("modulation.list", "routes", json::object());
    REQUIRE(routes.size() == static_cast<std::size_t>(kRoutes));
    for (std::size_t i = 0; i < routes.size(); ++i) {
        CHECK(routes[i].at("index") == i);
        CHECK_FALSE(routes[i].contains("chain"));
    }
    const json narrow = agent.call("modulation.list", json{{"query", "pattern_layer_07/control_03"}}).at("result");
    REQUIRE(narrow.at("routes").size() == 1);
    CHECK(narrow.at("detail") == true);
    CHECK(narrow.at("routes").at(0).contains("chain"));
    CHECK(narrow.at("routes").at(0).contains("liveness"));
    CHECK(pages("modulation.list", "routes", json{{"detail", true}}).size() == routes.size());

    std::set<std::string> names;
    const std::size_t signals = agent.call("signal.list").at("result").at("matched").get<std::size_t>();
    for (const json& s : pages("signal.list", "signals", json::object())) {
        names.insert(s.at("name").get<std::string>());
    }
    CHECK(names.size() == signals);
    CHECK(pages("signal.list", "sources", json::object(), "sourcesOffset", "sourcesNextOffset").size() ==
          agent.call("signal.list").at("result").at("sourcesMatched").get<std::size_t>());
    const json wave = agent.call("signal.list", json{{"query", "slow_wave_123"}}).at("result");
    REQUIRE(wave.at("sources").size() == 1);
    CHECK(wave.at("sources").at(0).contains("settings"));
    CHECK(wave.at("signals").at(0).contains("max"));

    const std::vector<json> layers = pages("shader.list", "layers", json::object());
    REQUIRE(layers.size() == static_cast<std::size_t>(kLayers));
    CHECK(layers[3].at("inputs").at(2) == json{{"name", "control_02"}, {"value", 0.5}});
    const json one = agent.call("shader.list", json{{"name", "pattern_layer_03"}}).at("result");
    REQUIRE(one.at("layers").size() == 1);
    CHECK(one.at("layers").at(0).at("inputs").at(2).at("parameter") == "shader/pattern_layer_03/control_02");
    CHECK(agent.call("shader.list", json{{"name", "no_such_layer"}}).at("error").at("code") == "NOT_FOUND");

    CHECK(pages("timeline.find_tracks", "tracks", json::object()).size() == static_cast<std::size_t>(kRoutes));
}

TEST_CASE("Organising a big timeline answers with the groups it changed; one group's members come on request",
          "[ai][tools][answers][readable][timeline]") {
    BigProject big;
    Agent agent(*big.session);
    const json all = agent.call("timeline.organise", json{{"groups", big.plan}}).at("result");
    CHECK(all.at("changedCount") == kGroups);
    CHECK(all.at("placedCount") == kRoutes);
    CHECK(all.at("madeCount") == kGroups);
    CHECK(all.at("placed").size() == 20);
    CHECK(all.at("skippedCount") == 0);
    // A second pass that moves one route touches two groups, and says so of those two only.
    const json moved = agent.call("timeline.organise", json{{"groups", json::array({{{"name", "Pattern family 03"},
                                                                                      {"routes", json::array({big.plan[4]["routes"][0]})}}})}})
                           .at("result");
    CHECK(moved.at("changedCount") == 2);
    CHECK(moved.at("groupCount") == kGroups);
    REQUIRE(moved.at("groups").size() == 2);
    CHECK(moved.at("placed") == json::array({big.plan[4]["routes"][0]}));

    const json list = agent.call("timeline.list_groups").at("result");
    REQUIRE(list.at("groups").size() == static_cast<std::size_t>(kGroups));
    std::size_t routes = 0;
    for (const json& g : list.at("groups")) {
        CHECK_FALSE(g.contains("members"));
        CHECK(g.contains("folded"));
        routes += g.at("counts").at("routes").get<std::size_t>();
    }
    CHECK(routes == static_cast<std::size_t>(kRoutes));
    const json one = agent.call("timeline.list_groups", json{{"group", "Pattern family 09"}}).at("result");
    REQUIRE(one.at("groups").size() == 1);
    CHECK(one.at("memberCount") == big.plan[9]["routes"].size());
    CHECK(one.at("groups").at(0).at("members").at(0) == json{{"route", big.plan[9]["routes"][0]}});
    CHECK(agent.call("timeline.list_groups", json{{"group", "No such group"}}).at("success") == false);
}

TEST_CASE("A long job answers with its problems, worst first, and the rest of its record can be read", "[ai][tools][answers][readable][jobs]") {
    BigProject big;
    const std::string film = big.longSequence();
    const std::string rehearsal = big.longRehearsal();
    Agent agent(*big.session);

    const json e = agent.call("job.wait", json{{"id", rehearsal}});
    const json& verdict = e.at("result").at("verdict");
    INFO(verdict.dump(1));
    CHECK(verdict.at("worked") == true);
    CHECK(verdict.at("problems").at("count") == 3);
    CHECK(verdict.at("problems").at("worst").at(0).get<std::string>().starts_with("40 key(s) change nothing: 21, 22"));
    CHECK(verdict.at("problems").at("worst").at(1).get<std::string>().starts_with("12 key(s) are weak"));
    CHECK(verdict.at("numbers").at("notesPlayed") == 900);
    CHECK(verdict.at("numbers").at("keysDead") == 40);
    CHECK(verdict.at("files").at("count") == 1);
    CHECK(verdict.at("checked") == "900 note(s) over 360.0 s, against 600 route(s)");
    CHECK(e.at("summary").get<std::string>().find("40 key(s) change nothing") != std::string::npos);
    CHECK(e.at("result").at("result").at("rehearsal").at("keys").at("dead").at("notes").size() == 40);

    // Every value of the loudest moment, page by page, from the job itself.
    const json& leftOut = e.at("result").at("leftOut");
    INFO(leftOut.dump(1));
    const std::string part = "/result/rehearsal/loudest/values";
    CHECK(std::ranges::any_of(leftOut, [&](const json& g) { return g.at("part") == part && g.at("of") == kRoutes; }));
    json values = json::object();
    json offset = 0;
    for (int page = 0; page < 20 && !offset.is_null(); ++page) {
        const json r = agent.call("session.read_answer", json{{"id", rehearsal}, {"part", part}, {"offset", offset}});
        REQUIRE(r.at("success") == true);
        CHECK_FALSE(tooLarge(r));
        values.update(r.at("result").at("value"));
        offset = r.at("result").at("nextOffset");
    }
    CHECK(values.size() == static_cast<std::size_t>(kRoutes));

    const json f = agent.call("job.status", json{{"id", film}}).at("result");
    CHECK(f.at("outputs").size() == 5);
    CHECK(f.at("verdict").at("files").at("count") == 3600);
    CHECK(f.at("verdict").at("problems").at("worst").at(0).get<std::string>().starts_with("the light flashes"));
    CHECK(f.at("result").at("warnings").size() == 1);
    CHECK_FALSE(f.at("result").contains("outputs")); // the same files twice
    const json last = agent.call("session.read_answer", json{{"id", film}, {"part", "/outputs"}, {"offset", 3599}}).at("result");
    CHECK(last.at("value").at(0).at("frame") == 3599);
    CHECK(last.at("nextOffset").is_null());
    CHECK(agent.call("session.read_answer", json{{"id", film}, {"part", "/no/such"}}).at("error").at("code") == "NOT_FOUND");

    // Inside AV Gen the record is whole: the panels, the scripts and avgen call read every file and hash.
    const api::CallResult whole = big.session->call("job.status", json{{"id", film}});
    CHECK(whole.result.at("outputs").size() == 3600);
    CHECK(whole.result.at("result").at("frameHashes").size() == 3600);
    CHECK_FALSE(whole.result.contains("verdict"));
}

TEST_CASE("A verdict says a job failed and why, that it still runs, and counts more problems than it tells", "[answers][readable][jobs]") {
    json record{{"id", "job-1"}, {"state", "failed"}, {"outputs", json::array()}, {"result", {{"warnings", json::array()}}},
                {"error", {{"code", "INTERNAL"}, {"message", "the picture could not be written"}, {"recovery", "free some space"}}}};
    for (int i = 0; i < 40; ++i) {
        record["result"]["warnings"].push_back(fmt::format("warning {}", i));
    }
    json v = api::jobVerdict(record);
    CHECK(v.at("worked") == false);
    CHECK(v.at("problems").at("count") == 41);
    CHECK(v.at("problems").at("worst").size() == 8);
    CHECK(v.at("problems").at("worst").at(0) == "the picture could not be written (free some space)");
    record["state"] = "running";
    CHECK(api::jobVerdict(record).at("worked").is_null());
    // Findings: an error before a warning, a remark not at all.
    record = json{{"id", "job-2"}, {"state", "succeeded"}, {"outputs", json::array()}, {"error", nullptr},
                  {"result", {{"findings", json::array({{{"severity", "warning"}, {"message", "later"}}, {{"severity", "info"}, {"message", "no"}},
                                                        {{"severity", "error"}, {"message", "first"}, {"pointer", "/a"}}})}}}};
    v = api::jobVerdict(record);
    CHECK(v.at("problems") == json{{"count", 2}, {"worst", {"/a: first", "later"}}});
}

TEST_CASE("An answer that is too large anyway comes in part, and only the agent it was sent to can read the rest",
          "[ai][mcp][answers][readable]") {
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Test, "net", "1"};
    ai::Tool huge;
    huge.definition.name = "test.huge";
    huge.definition.title = "test";
    huge.definition.description = "a test-only tool that takes nothing and answers with a great deal";
    huge.definition.inputSchema = ai::schema::object(json::object());
    huge.definition.annotations.readOnly = true;
    huge.execute = [](const json&, ai::ToolContext&) -> ai::ToolResult {
        json rows = json::array();
        for (int i = 0; i < 2000; ++i) {
            rows.push_back({{"row", i}, {"text", "caf\u00e9 \"quoted\"\n"}});
        }
        return ai::ToolResult::ok(json{{"rows", rows}, {"count", 2000}, {"warnings", json::array({std::string(3000, 'w')})}}, "2000 rows");
    };
    o.extraTools = {huge};
    auto made = api::Session::create(std::move(o), host);
    REQUIRE(made.has_value());
    const std::unique_ptr<api::Session> session = std::move(*made);
    session->pump();
    Agent one(*session, "engine");
    Agent other(*session, "art");
    Agent without(*session, "art", [](std::string_view tool) { return tool != api::kReadAnswerTool; });

    const json e = one.call("test.huge");
    CHECK(one.characters <= api::kMcpAnswerBudgetChars);
    CHECK(e.at("success") == true);
    CHECK(e.at("result").at("count") == 2000);
    CHECK(e.at("result").at("rows").size() > 100);
    CHECK(e.at("result").at("warnings").at(0).get<std::string>().size() == 3000); // whole, whatever else is cut
    const json warning = lastTooLarge(e);
    REQUIRE(warning.is_object());
    CHECK(warning.at("message").get<std::string>().find("session.read_answer") != std::string::npos);
    const std::string id = warning.at("id").get<std::string>();
    REQUIRE(warning.at("leftOut").at(0).at("part") == "/result/rows");
    CHECK(warning.at("leftOut").at(0).at("of") == 2000);

    // From where the first part stopped to the end, every row once.
    std::size_t row = e.at("result").at("rows").size();
    json offset = row;
    for (int page = 0; page < 50 && !offset.is_null(); ++page) {
        const json r = one.call("session.read_answer", json{{"id", id}, {"part", "/result/rows"}, {"offset", offset}});
        REQUIRE(r.at("success") == true);
        CHECK_FALSE(tooLarge(r));
        for (const json& v : r.at("result").at("value")) {
            CHECK(v.at("row") == row++);
        }
        offset = r.at("result").at("nextOffset");
    }
    CHECK(row == 2000);
    CHECK(one.call("session.read_answer", json{{"id", id}, {"part", "/result/none"}}).at("error").at("code") == "NOT_FOUND");
    CHECK(one.call("session.read_answer", json{{"id", id}}).at("success") == true); // all of it, in pages

    // Not another agent's, though it asks by the right id.
    const json refused = other.call("session.read_answer", json{{"id", id}});
    CHECK(refused.at("error").at("code") == "NOT_FOUND");
    // An agent without the tool is not told to use it.
    const json bare = lastTooLarge(without.call("test.huge"));
    CHECK_FALSE(bare.contains("id"));
    CHECK(bare.at("message").get<std::string>().find("read_answer") == std::string::npos);

    // Eight are kept; the ninth pushes out the first, and it says so.
    for (int i = 0; i < 8; ++i) {
        (void)one.call("test.huge");
    }
    const json gone = one.call("session.read_answer", json{{"id", id}});
    CHECK(gone.at("success") == false);
    CHECK(gone.at("error").at("message").get<std::string>().find("only the last 8 large answers") != std::string::npos);
    CHECK(one.call("session.read_answer", json{{"id", "answer-9"}}).at("success") == true);
}

TEST_CASE("Every agent that can be sent a long answer can read the rest of it", "[ai][answers][readable][agents]") {
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    auto made = api::Session::create(api::SessionOptions{}, host);
    REQUIRE(made.has_value());
    for (const char* role : {"avgen", "engine", "art", "reviewer"}) {
        INFO(role);
        CHECK(ai::roleMayCall(role, "session.read_answer", (*made)->tools()));
    }
}

TEST_CASE("A value cut to a size is valid JSON, keeps its warnings whole and names what it left out", "[answers][readable]") {
    json value{{"name", "x"}, {"flag", false}, {"errors", json::array({std::string(2000, 'e')})}, {"text", std::string(9000, 't')}, {"wide", json::object()}, {"deep", {{"list", json::array()}}}};
    for (int i = 0; i < 1000; ++i) {
        value["wide"][fmt::format("some/long/key/{:04}", i)] = i;
        value["deep"]["list"].push_back({{"i", i}, {"s", "\u00fc\u00fc\u00fc"}});
    }
    for (const std::size_t budget : {3000u, 5000u, 12000u, 30000u}) {
        INFO(budget);
        std::vector<json> leftOut;
        const json cut = api::firstPart(value, budget, "", leftOut);
        const std::string text = cut.dump();
        CHECK(text.size() <= budget + 200);
        CHECK(json::parse(text) == cut);
        CHECK(cut.at("name") == "x");
        CHECK(cut.at("flag") == false);
        CHECK(cut.at("errors") == value.at("errors"));
        CHECK_FALSE(leftOut.empty());
        for (const json& gap : leftOut) { // every place named can be read
            CHECK(api::readPart(value, gap.at("part").get<std::string>(), 0).has_value());
            CHECK(gap.at("shown") < gap.at("of"));
        }
    }
    // Text pages join to the whole, never inside a character.
    json text{{"t", std::string()}};
    for (int i = 0; i < 5000; ++i) {
        text["t"].get_ref<std::string&>() += "\u00e9\n";
    }
    std::string joined;
    for (json offset = 0; !offset.is_null();) {
        const auto part = api::readPart(text, "/t", offset.get<std::size_t>(), 1000);
        REQUIRE(part.has_value());
        CHECK_NOTHROW((void)part->dump()); // dump refuses broken UTF-8
        joined += part->at("value").get<std::string>();
        offset = part->at("nextOffset");
    }
    CHECK(joined == text.at("t").get<std::string>());
}
