// ADR-2365/2366: Inspect's reads at Neon Dreams-scale rules (A3 section 4.6), counted per tool per frame against a
// real Session on a real project. `SessionClient` counts every call it makes in a frame (`lastFrame().callsPerTool`);
// these tests drive the inspection model frame by frame, as Studio does, and assert what it called.
//
//   - steady state: no Session read per frame but the poller's session.info, whatever is open;
//   - a value edit refetches the inspected node's values once, after the 250 ms debounce, and not the structure;
//   - a structural edit refetches the structure once;
//   - an asset detail's used-by reads the scene document once per scene revision, never in a show;
//   - every tool Inspect calls is a read.

#include "api/session.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "support/gltf_fixture.hpp"
#include "ui/inspect/inspect_model.hpp"
#include "ui/session/info_poller.hpp"
#include "ui/session/operator_session.hpp"
#include "ui/session/session_client.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/studio/store.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;
namespace us = avgen::ui::session;
namespace ins = avgen::ui::inspect;
using ms = std::chrono::milliseconds;

namespace {

struct Studio {
    fs::path home;
    fs::path folder;
    fs::path outside;
    fs::path glb;
    app::Engine engine{app::EngineMode::Offline};
    app::EditSystem edits;
    std::unique_ptr<api::LocalHost> host;
    std::unique_ptr<us::OperatorSession> op;
    std::unique_ptr<us::SessionClient> client;
    std::unique_ptr<us::InfoPoller> poller;
    ui::studio::StudioStore store;
    std::unique_ptr<ins::InspectModel> model;
    std::chrono::steady_clock::time_point now = std::chrono::steady_clock::time_point{} + std::chrono::hours{5};
    ins::Visible visible{true, true, false, false};
    std::map<std::string, std::size_t> everyCall; // every tool the model or poller called, all frames
    bool forceShow = false;                       // stands in for session.info's show (an output open)

    Studio() {
        home = fs::temp_directory_path() / ("avgen-inspect-model-" + std::to_string(::getpid()));
        fs::remove_all(home);
        fs::create_directories(home);
        edits.attach(&engine);
        host = std::make_unique<api::LocalHost>(engine);
        us::OperatorRoots roots;
        roots.granted = {home};
        outside = home / "downloads"; // a folder the person's session may read, as Desktop and Downloads are
        fs::create_directories(outside);
        roots.readRoots = {outside};
        auto made = us::OperatorSession::create(*host, engine, edits, us::operatorSessionOptions(roots));
        REQUIRE(made.has_value());
        op = std::move(*made);
        op->session().pump();
        folder = home / "show";
        const auto created =
            op->session().call("project.create", json{{"path", (folder / "show.json").string()}, {"scene", "empty"}});
        INFO((created.error ? created.error->message : std::string{}));
        REQUIRE(created.success);
        const auto tmp = testsupport::writeTriangleGlb("inspect_model");
        glb = folder / "tri.glb";
        fs::copy_file(tmp, glb, fs::copy_options::overwrite_existing);
        fs::copy_file(tmp, outside / "tripod.glb", fs::copy_options::overwrite_existing);
        fs::remove(tmp);
        make("band", "group", "");
        for (int i = 0; i < 60; ++i) {
            make("m" + std::to_string(i), "gltf", "band");
        }
        make("loner", "gltf", "");
        client = std::make_unique<us::SessionClient>(op->session());
        poller = std::make_unique<us::InfoPoller>(*client);
        model = std::make_unique<ins::InspectModel>(*client, store);
        model->resolve = &ins::weaklyCanonical;
    }
    ~Studio() {
        model.reset();
        poller.reset();
        client.reset();
        op.reset();
        std::error_code ec;
        fs::remove_all(home, ec);
    }

    void make(const std::string& name, const std::string& kind, const std::string& parent) {
        json args{{"name", name}, {"kind", kind}};
        if (kind == "gltf") {
            args["asset"] = glb.string();
        }
        if (!parent.empty()) {
            args["parent"] = parent;
        }
        const auto r = op->session().call("scene.create_node", args);
        INFO(name << ": " << (r.error ? r.error->message : std::string{}));
        REQUIRE(r.success);
    }

    // One Studio frame: the host queue, the client's frame start, the poller, the store, the model.
    void frame(ms step = ms{16}) {
        now += step;
        op->session().pump();
        client->beginFrame();
        for (const auto& [tool, n] : client->lastFrame().callsPerTool) {
            everyCall[tool] += n;
        }
        if (poller->tick(now) && poller->latest()) {
            (void)store.applyInfo(*poller->latest());
        }
        if (forceShow) {
            store.show.active = true;
        }
        model->update(now, visible);
        std::this_thread::sleep_for(ms{1}); // the call runner's turn
    }
    template <typename Pred>
    bool frameUntil(Pred done, int frames = 3000) {
        for (int i = 0; i < frames && !done(); ++i) {
            frame();
        }
        return done();
    }
    // The calls the last completed frame made, not counting the poller's session.info.
    std::map<std::string, std::size_t> lastFrameReads() const {
        std::map<std::string, std::size_t> out;
        for (const auto& [tool, n] : client->lastFrame().callsPerTool) {
            if (tool != "session.info") {
                out[tool] = n;
            }
        }
        return out;
    }
    // Runs frames until two in a row counted no call but session.info. A frame's calls are counted by the next frame's start,
    // and under load a wave's results can land in the very frame that made it, so a wait on "the values are known" can end
    // before the wave has been counted at all: it would then be counted as the steady state's. The steady check below
    // still fails for a model that keeps calling, which never goes quiet and leaves this loop at its bound.
    void settle(int bound = 200) {
        int quiet = 0;
        for (int i = 0; i < bound && quiet < 2; ++i) {
            frame();
            quiet = lastFrameReads().empty() ? quiet + 1 : 0;
        }
    }
    // Runs `frames` frames; returns every call other than session.info that they made, by tool.
    std::map<std::string, std::size_t> steady(int frames) {
        std::map<std::string, std::size_t> out;
        for (int i = 0; i < frames; ++i) {
            frame();
            for (const auto& [tool, n] : lastFrameReads()) {
                out[tool] += n;
            }
        }
        frame(); // the last frame's calls are counted when it closes
        for (const auto& [tool, n] : lastFrameReads()) {
            out[tool] += n;
        }
        return out;
    }
};

std::string describe(const std::map<std::string, std::size_t>& calls) {
    std::string out;
    for (const auto& [tool, n] : calls) {
        out += tool + " x" + std::to_string(n) + "; ";
    }
    return out.empty() ? "(none)" : out;
}

} // namespace

TEST_CASE("Inspect makes no Session read per frame beyond session.info, with the outline and a node inspected",
          "[ui][inspect][reads]") {
    Studio s;
    REQUIRE(s.frameUntil([&] { return s.store.session.projectOpen(); }));
    s.store.select({ui::SelectionRef{ui::SelectionRef::Kind::Node, "m5"}});
    REQUIRE(s.frameUntil([&] {
        return s.model->summaryKnown() && s.model->nodeFacts() && s.model->materials() && s.model->drivenByKnown();
    }));
    CHECK(s.model->tree().size() == 62);
    REQUIRE(s.model->tree().roots().size() == 2); // band (60 children) and loner
    REQUIRE(s.model->nodeFacts()->parent == "band");

    // Steady: a hundred frames, nothing but the poller (once the first wave of fetches has been made and counted).
    s.settle();
    const auto calls = s.steady(100);
    INFO(describe(calls));
    CHECK(calls.empty());

    // Scrolling and searching the outline is client-side: no call at all.
    ins::OutlineView view;
    view.open.insert("band");
    const auto before = s.client->thisFrame().callsPerTool;
    for (int i = 0; i < 50; ++i) {
        view.search = i % 2 ? "m1" : "";
        (void)s.model->tree().rows(view);
    }
    CHECK(s.client->thisFrame().callsPerTool == before);
}

TEST_CASE("A value edit refetches the subject's values once after 250 ms, and never the structure",
          "[ui][inspect][reads]") {
    Studio s;
    REQUIRE(s.frameUntil([&] { return s.store.session.projectOpen(); }));
    s.store.select({ui::SelectionRef{ui::SelectionRef::Kind::Node, "m5"}});
    REQUIRE(s.frameUntil([&] { return s.model->summaryKnown() && s.model->nodeFacts() && s.model->drivenByKnown(); }));
    (void)s.steady(20);

    // Another client moves the node (the assistant, say): the project revision moves, the scene's does not.
    const auto moved = s.op->session().call("parameter.set", json{{"path", "nodes/m5/position"}, {"value", {1, 2, 3}}});
    REQUIRE(moved.success);
    const auto calls = s.steady(60); // ~1 s: the poller sees it within 250 ms, the debounce is 250 ms more
    INFO(describe(calls));
    CHECK(calls.count("scene.get_node") == 1);
    CHECK(calls.count("scene.get_summary") == 0);
    CHECK(calls.at("scene.get_node") == 1);
    REQUIRE(s.model->nodeFacts()->position);
    CHECK(s.model->nodeFacts()->position->at(2) == 3.0);

    // A structural edit moves the scene revision: the structure is read again, once.
    s.make("late", "gltf", "");
    const auto again = s.steady(60);
    INFO(describe(again));
    CHECK(again.count("scene.get_summary") == 1);
    CHECK(s.model->tree().size() == 63);
}

TEST_CASE("Used-by reads the scene document once per scene revision while a detail is open, never in a show",
          "[ui][inspect][reads][assets]") {
    Studio s;
    s.visible = ins::Visible{true, true, true, false};
    REQUIRE(s.frameUntil([&] { return s.store.session.projectOpen(); }));
    // Nothing open: no document read at all.
    (void)s.steady(30);
    CHECK(s.model->documentReads() == 0);
    // Opening an asset (never loading it): its detail, then its users.
    s.store.inspect({ui::studio::InspectedSubject::Kind::Asset, {}, s.glb.string(), {}});
    REQUIRE(s.frameUntil([&] { return s.model->assetDetail() && s.model->usedBy().known; }));
    CHECK(s.model->usedBy().nodes.size() == 61); // the 60 band members and the loner
    CHECK(s.model->documentReads() == 1);
    const auto calls = s.steady(100);
    INFO(describe(calls));
    CHECK(calls.count("document.get") == 0);
    CHECK(s.model->documentReads() == 1);
    // A value edit is not a scene revision: no document read.
    REQUIRE(s.op->session().call("parameter.set", json{{"path", "nodes/m5/position"}, {"value", {0, 0, 1}}}).success);
    (void)s.steady(60);
    CHECK(s.model->documentReads() == 1);
    // A show holds it.
    s.forceShow = true;
    s.make("late", "gltf", "");
    (void)s.steady(60);
    CHECK(s.model->usedBy().heldForShow);
    CHECK(s.model->documentReads() == 1);
}

TEST_CASE("Every tool Inspect calls is a read", "[ui][inspect][reads]") {
    Studio s;
    s.visible = ins::Visible{true, true, true, true};
    REQUIRE(s.frameUntil([&] { return s.store.session.projectOpen(); }));
    s.store.select({ui::SelectionRef{ui::SelectionRef::Kind::Node, "m5"}});
    REQUIRE(s.frameUntil([&] { return s.model->nodeFacts() && s.model->nodeAsset() && s.model->assetsKnown(); }));
    s.model->requestProbe("m5", 1920, 1080);
    s.model->find('@', "m1", s.now);
    REQUIRE(s.frameUntil([&] { return !s.model->probePending() && !s.model->findPending(); }));
    s.model->find('#', "tri", s.now);
    REQUIRE(s.frameUntil([&] { return !s.model->findPending() && !s.model->found().empty() && s.model->found()[0].id != "m1"; }));
    for (const ins::FoundItem& f : s.model->found()) { // ADR-3442: typing here never looks through the person's folders
        CHECK(f.id.find("tripod") == std::string::npos);
    }
    s.store.inspect({ui::studio::InspectedSubject::Kind::Asset, {}, s.glb.string(), {}});
    REQUIRE(s.frameUntil([&] { return s.model->usedBy().known; }));
    (void)s.steady(5);
    std::set<std::string> called;
    for (const auto& [tool, n] : s.everyCall) {
        called.insert(tool);
    }
    INFO(describe(s.everyCall));
    CHECK(called.contains("scene.get_summary"));
    CHECK(called.contains("render.probe"));
    CHECK(called.contains("scene.find_nodes"));
    CHECK(called.contains("asset.list"));
    for (const std::string& tool : called) {
        bool readOnly = false;
        for (const us::ToolId& t : us::tool::kAll) {
            if (t.name == tool) {
                readOnly = t.readOnly;
            }
        }
        INFO(tool);
        CHECK(readOnly);
    }
}
