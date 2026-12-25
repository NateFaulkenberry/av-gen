// An edit of the scene's contact rules is one step on Studio's undo history, by whichever tool or request it was made, and
// what the scene does about its contacts follows the undo: what the rules are, what they answer and what a frame draws.

#include "ai/transaction.hpp"
#include "api/session.hpp"
#include "app/ai_edit_sink.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "core/time.hpp"
#include "scene/composition.hpp"
#include "support/contact_answers.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

// The clearing with rules of its own, open under Studio's edit history.
struct Studio {
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;
    app::EditSystem edits;
    std::unique_ptr<app::EditHistoryTransactionSink> sink;

    Studio() {
        const fs::path file = test::contacts::scratch() / "undo.scene.json";
        std::ofstream(file) << test::contacts::ruledClearing().dump(1);
        REQUIRE(engine.loadFile(file).has_value());
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
        edits.attach(&engine);
        sink = std::make_unique<app::EditHistoryTransactionSink>(engine, edits, s->transactionSink());
        REQUIRE(s->setTransactionSink(sink.get()).has_value());
    }
    ~Studio() { static_cast<void>(s->setTransactionSink(nullptr)); }

    json call(const std::string& tool, const json& args, const api::CallOptions& options = {}) {
        const auto r = s->call(tool, args, options);
        INFO(tool << " " << args.dump() << ": " << (r.error ? r.error->message : std::string("ok")));
        REQUIRE(r.success);
        return r.result;
    }
    [[nodiscard]] json rules() const { return contact::rulesToJson(engine.composition()->contactRules()); }
    [[nodiscard]] std::size_t steps() const { return edits.history().undoSize(); }
    void undo() { REQUIRE(edits.history().undo(engine).ok()); }
    void redo() { REQUIRE(edits.history().redo(engine).ok()); }

    // What contact.responses says of the piece.
    json answers() {
        const json range{{"start", 0.0}, {"end", 6.0}, {"limit", 500}};
        json r = call("contact.responses", range);
        if (r.value("state", std::string{}) == "scanning") {
            call("job.wait", json{{"id", r.at("job")}, {"timeoutMs", 120000}});
            r = call("contact.responses", range);
        }
        REQUIRE(r.value("state", std::string{}) != "scanning");
        return json{{"responses", r.at("responses")}, {"signals", r.at("signals")}, {"rules", r.at("rules")}};
    }
    // What the frame at `seconds` draws of them, exactly, and what the fill light a rule pulses is at.
    std::string frame(double seconds) {
        engine.seekSeconds(seconds);
        FrameTime t;
        t.renderTime = seconds;
        t.frameIndex = static_cast<std::uint64_t>(seconds * 60.0);
        engine.update(t);
        std::ostringstream out;
        out << std::hexfloat;
        const auto put = [&](const glm::vec3& v) { out << v.x << ',' << v.y << ',' << v.z << ' '; };
        const scene::ContactAnswers& a = engine.composition()->scene().answers;
        for (const scene::ContactGlow& g : a.glows) {
            out << "\nglow ";
            put(g.at);
            put(g.radiance);
            out << g.radius;
        }
        for (const scene::ContactBurst& b : a.bursts) {
            out << "\nburst ";
            put(b.at);
            put(b.color);
            out << b.count << ' ' << b.age << ' ' << b.seed;
        }
        for (const scene::WaterContact& r : a.ripples) {
            out << "\nripple ";
            put(r.position);
            out << r.radius << ' ' << r.strength << ' ' << r.age;
        }
        out << "\nfill " << engine.params().find("lights/fill/intensity")->finalComponent(0);
        return out.str();
    }
};

struct Row {
    std::string name;
    std::string tool;
    json args;
};

const std::vector<Row>& rows() {
    static const std::vector<Row> all = {
        {"a new rule", "contact.set_rule",
         {{"name", "steps"}, {"when", {{"kind", "foot"}}}, {"do", json::array({{{"glow", {{"fade", 3.0}}}}})}}},
        {"a changed rule", "contact.set_rule",
         {{"name", "footlights"}, {"do", json::array({{{"glow", {{"color", {1.0, 0.1, 0.1}}, {"intensity", 9.0}}}}})}}},
        {"a rule taken away", "contact.set_rule", {{"name", "footlights"}, {"remove", true}}},
        {"a surface", "contact.set_surface", {{"name", "carpet"}, {"match", {{"material", "moss"}}}}},
        {"a surface taken away", "contact.set_surface", {{"name", "glowmoss"}, {"remove", true}}},
        {"a rule changed for some seconds", "contact.set_override",
         {{"rule", "footlights"}, {"from", 0.0}, {"to", 8.0}, {"enabled", false}}},
        {"the budgets", "contact.set_tier", {{"budgets", {{"glow", {{"featured", 0}}}}}}},
        {"the sounds off", "contact.set_sound", {{"on", false}}},
        {"the sounds lower", "contact.set_sound", {{"level", -9.0}}},
        {"a patch of the scene's document", "document.patch",
         {{"document", "scene"}, {"patch", json::array({{{"op", "remove"}, {"path", "/contacts/rules/0"}}})}}},
    };
    return all;
}

// A second at which the visitor's steps glow.
constexpr double kAt = 4.0;

} // namespace

TEST_CASE("every tool that sets a contact rule is among those whose undo is tested", "[contact][undo][api][adr3238]") {
    Studio studio;
    std::size_t found = 0;
    for (const ai::Tool* tool : studio.s->tools().all()) {
        const std::string& name = tool->definition.name;
        if (!name.starts_with("contact.") || !tool->definition.annotations.mutatesProject) {
            continue;
        }
        INFO(name);
        ++found;
        CHECK(tool->definition.annotations.undoable);
        CHECK(std::any_of(rows().begin(), rows().end(), [&](const Row& r) { return r.tool == name; }));
    }
    CHECK(found >= 4);
}

TEST_CASE("an edit of the contact rules is one undo step, there and back", "[contact][undo][api][adr3238]") {
    for (const Row& row : rows()) {
        DYNAMIC_SECTION(row.name) {
            Studio studio;
            const json before = studio.rules();
            const std::size_t steps = studio.steps();
            studio.call(row.tool, row.args);
            const json after = studio.rules();
            REQUIRE(after != before);
            REQUIRE(studio.steps() == steps + 1);
            studio.undo();
            CHECK(studio.rules() == before);
            CHECK(studio.steps() == steps);
            studio.redo();
            CHECK(studio.rules() == after);
            CHECK(studio.steps() == steps + 1);
        }
    }
}

TEST_CASE("a contact edit that changes nothing or is refused leaves no undo step", "[contact][undo][api][adr3238]") {
    Studio studio;
    studio.call("contact.set_rule", rows()[0].args);
    const std::size_t steps = studio.steps();
    studio.call("contact.set_rule", rows()[0].args); // the same again
    CHECK(studio.steps() == steps);
    CHECK_FALSE(studio.s->call("contact.set_rule", json{{"name", "gone"}, {"remove", true}}).success);
    CHECK(studio.steps() == steps);
}

TEST_CASE("what answers a contact and what a frame draws follow the undo and the redo", "[contact][undo][api][seek][adr3238]") {
    Studio studio;
    const json answersBefore = studio.answers();
    const std::string frameBefore = studio.frame(kAt);
    REQUIRE(frameBefore.find("glow") != std::string::npos);
    studio.call("contact.set_rule", rows()[1].args);
    const json answersAfter = studio.answers();
    const std::string frameAfter = studio.frame(kAt);
    CHECK(answersAfter != answersBefore);
    CHECK(frameAfter != frameBefore);

    REQUIRE(studio.steps() == 1);
    studio.undo();
    CHECK(studio.answers() == answersBefore);
    CHECK(studio.frame(kAt) == frameBefore);
    studio.redo();
    CHECK(studio.answers() == answersAfter);
    CHECK(studio.frame(kAt) == frameAfter);
}

TEST_CASE("a route driven by a contact's signal is heard again after an undo", "[contact][undo][api][seek][adr3238]") {
    Studio studio;
    params::ModRoute r;
    r.source = "contact.step";
    r.target = "lights/key/intensity";
    r.amount = 2.0f;
    r.chain.envelope = params::EnvelopeMode::PeakHold;
    r.chain.envelopeHoldMs = 4000.0f;
    studio.engine.modulator().addRoute(r);
    studio.engine.rebind();
    const auto key = [&] {
        static_cast<void>(studio.frame(kAt));
        return studio.engine.params().find("lights/key/intensity")->finalComponent(0);
    };
    const float before = key();
    REQUIRE(before > 1.0f);
    studio.call("contact.set_rule", {{"name", "count"}, {"remove", true}});
    CHECK(key() < before);
    REQUIRE(studio.steps() == 1);
    studio.undo();
    CHECK(key() == before);
}

TEST_CASE("contact edits made inside a request go back with the request's one undo", "[contact][undo][api][adr3238]") {
    const bool alone = GENERATE(true, false);
    INFO((alone ? "contact edits alone" : "with an edit of the scene"));
    Studio studio;
    const auto fill = [&] { return studio.engine.params().find("lights/fill/intensity")->baseComponent(0); };
    const json rules = studio.rules();
    const float light = fill();
    const std::string drawn = studio.frame(kAt);

    api::CallOptions in;
    in.transaction = studio.call("transaction.begin", {{"label", "Make the moss glow red"}}).at("id").get<std::string>();
    studio.call("contact.set_rule", rows()[1].args, in);
    studio.call("contact.set_surface", rows()[3].args, in);
    studio.call("contact.set_tier", rows()[6].args, in);
    if (!alone) {
        studio.call("parameter.set", {{"path", "lights/fill/intensity"}, {"value", 2.5}}, in);
    }
    studio.call("transaction.commit", {{"id", *in.transaction}});
    const json changed = studio.rules();
    REQUIRE(changed != rules);
    REQUIRE(studio.steps() == 1);
    CHECK(studio.edits.history().undoLabel().find("Make the moss glow red") != std::string::npos);
    studio.undo();
    CHECK(studio.steps() == 0);
    CHECK(studio.rules() == rules);
    CHECK(fill() == light);
    CHECK(studio.frame(kAt) == drawn);
    studio.redo();
    CHECK(studio.rules() == changed);
    CHECK((alone || fill() == 2.5f));
}
