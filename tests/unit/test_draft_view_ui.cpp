// 114 Phase D2: the Draft view's UI half (A3 section 4.4), ImGui-free: the model that reads `view.get_state` and calls
// `view.set_mode` and `render.capture`, the badge text, the switch's states, the forced-Full chip, the still's staleness
// rule, the particle pre-roll badge and the Draft label on Create's results.
//
// The acceptance demo's four steps, as tests:
//   1. Switch to Draft: the badge lists exactly the engine's rows.          [D2-1]
//   2. Render this view: progress shows, the still is marked `FULL · offline path`.   [D2-2]
//   3. Move the camera: the still is dropped, and stays in the results.     [D2-3]
//   4. Open an output: the switch disables, and the chip reads `FULL · output open`.   [D2-4]
// plus the per-frame read count (one view.get_state, nothing else), the refusal text, and the Draft label.

#include "api/session.hpp"
#include "api/show_state.hpp"
#include "api/view_host.hpp"
#include "app/edit_system.hpp"
#include "app/engine.hpp"
#include "ui/draft/draft_logic.hpp"
#include "ui/draft/draft_model.hpp"
#include "ui/session/info_poller.hpp"
#include "ui/session/operator_session.hpp"
#include "ui/session/session_client.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/studio/store.hpp"
#include "ui/workspace/create_results_logic.hpp"
#include "ui/workspace/result_viewer_logic.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <thread>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;
namespace us = avgen::ui::session;
namespace dr = avgen::ui::draft;
using ms = std::chrono::milliseconds;

namespace {

// What Studio's Application does, without a renderer: the declarations and rows Neon Dreams reports, the refusal while
// an audience watches, and the forced Full (enforceViewForShow) with its reason.
class FakeView final : public api::ViewHost {
public:
    api::ShowFacts* show = nullptr;

    [[nodiscard]] api::ViewState viewState() const override {
        using rendering::DraftTreatment;
        api::ViewState s;
        s.mode = mode;
        s.reason = reason;
        if (show != nullptr && mode == rendering::ViewMode::Draft) {
            const api::ViewReason forced = api::forcedViewReason(api::showStateFor(*show));
            if (forced != api::ViewReason::None) { // enforceViewForShow: an audience sees the final picture, for good
                mode = rendering::ViewMode::Full;
                reason = forced;
                s.mode = mode;
                s.reason = reason;
            }
        }
        const auto bits = [](std::initializer_list<DraftTreatment> list) {
            std::uint8_t b = 0;
            for (const DraftTreatment t : list) {
                b = static_cast<std::uint8_t>(b | rendering::draftBit(t));
            }
            return b;
        };
        s.declared = {
            {"clouds", "Clouds", DraftTreatment::StandIn, "flat cloud layer",
             bits({DraftTreatment::Full, DraftTreatment::Reduced, DraftTreatment::StandIn})},
            {"shadows", "Shadows", DraftTreatment::Reduced, "", bits({DraftTreatment::Full, DraftTreatment::Reduced})},
            {"crowd", "Crowd", DraftTreatment::Reduced, "",
             bits({DraftTreatment::Full, DraftTreatment::Reduced, DraftTreatment::Hidden})},
            {"motionBlurDof", "Motion blur and DoF", DraftTreatment::Hidden, "",
             bits({DraftTreatment::Full, DraftTreatment::Hidden})}};
        if (s.mode == rendering::ViewMode::Draft) {
            s.features.push_back({"clouds", "Clouds", clouds, "flat cloud layer", ""});
            s.features.push_back({"shadows", "Shadows", DraftTreatment::Reduced, "", "1 cascade, 1024"});
            s.features.push_back({"crowd", "Crowd", DraftTreatment::Reduced, "", "posed 15 Hz, none beyond 300 m"});
            s.features.push_back({"motionBlurDof", "Motion blur and DoF", DraftTreatment::Hidden, "", ""});
        }
        s.clock = api::ViewClock::Frozen;
        return s;
    }
    [[nodiscard]] std::optional<ai::ToolError> setViewMode(const api::ViewRequest& r) override {
        ++applied;
        mode = r.mode;
        for (const auto& [f, t] : r.features) {
            if (f == "clouds") {
                clouds = t;
            }
        }
        reason = r.mode == rendering::ViewMode::Draft ? api::ViewReason::Requested : api::ViewReason::None;
        return std::nullopt;
    }
    [[nodiscard]] std::optional<api::ViewportPose> viewportCamera() const override { return std::nullopt; }

    mutable rendering::ViewMode mode = rendering::ViewMode::Full;
    rendering::DraftTreatment clouds = rendering::DraftTreatment::StandIn;
    mutable api::ViewReason reason = api::ViewReason::None;
    int applied = 0;
};

struct Studio {
    fs::path home;
    app::Engine engine{app::EngineMode::Offline};
    app::EditSystem edits;
    std::unique_ptr<api::LocalHost> host;
    std::unique_ptr<us::OperatorSession> op;
    std::unique_ptr<us::SessionClient> client;
    std::unique_ptr<us::InfoPoller> poller;
    ui::studio::StudioStore store;
    std::unique_ptr<dr::DraftModel> model;
    FakeView view;
    api::ShowFacts show;
    std::chrono::steady_clock::time_point now = std::chrono::steady_clock::time_point{} + std::chrono::hours{5};
    dr::StillKey key;

    Studio() {
        home = fs::temp_directory_path() / ("avgen-draft-ui-" + std::to_string(::getpid()));
        fs::remove_all(home);
        fs::create_directories(home);
        edits.attach(&engine);
        host = std::make_unique<api::LocalHost>(engine);
        view.show = &show;
        host->setViewHost(&view);
        host->setShowState([this] { return api::showStateFor(show); });
        us::OperatorRoots roots;
        roots.granted = {home};
        auto made = us::OperatorSession::create(*host, engine, edits, us::operatorSessionOptions(roots));
        REQUIRE(made.has_value());
        op = std::move(*made);
        op->session().pump();
        const auto created = op->session().call(
            "project.create", json{{"path", (home / "show" / "show.json").string()}, {"scene", "empty"}});
        INFO((created.error ? created.error->message : std::string{}));
        REQUIRE(created.success);
        client = std::make_unique<us::SessionClient>(op->session());
        poller = std::make_unique<us::InfoPoller>(*client);
        store.availability = us::AvailabilityCache(op->session()); // as Application does
        model = std::make_unique<dr::DraftModel>(*client, store);
        key.canvasWidth = 3600;
        key.canvasHeight = 1914;
        key.eye = {1.0f, 2.0f, 3.0f};
        key.aim = {0.0f, 1.0f, 0.0f};
        key.fovDegrees = 50.0f;
        model->host.key = [this] { return key; };
        model->host.projectFolder = [this] { return home / "show"; };
        model->host.playing = [] { return false; };
    }
    ~Studio() {
        model.reset();
        poller.reset();
        client.reset();
        op.reset();
        std::error_code ec;
        fs::remove_all(home, ec);
    }

    void frame(ms step = ms{16}) {
        now += step;
        op->session().pump();
        client->beginFrame();
        if (poller->tick(now) && poller->latest()) {
            (void)store.applyInfo(*poller->latest());
        }
        model->update(now, 0.016);
        std::this_thread::sleep_for(ms{1});
    }
    template <typename Pred>
    bool frameUntil(Pred done, int frames = 3000) {
        for (int i = 0; i < frames && !done(); ++i) {
            frame();
        }
        return done();
    }
    // Opens the project and waits for the first view report.
    void ready() {
        REQUIRE(frameUntil([&] { return store.session.projectOpen() && model->report().known; }));
    }
};

std::vector<std::string> rowSegments(const FakeView& v) {
    std::vector<std::string> out;
    for (const auto& f : v.viewState().features) {
        out.push_back(std::string(f.label) + ": " +
                      (f.treatment == rendering::DraftTreatment::StandIn && !f.standIn.empty()
                           ? f.standIn
                           : std::string(rendering::draftTreatmentName(f.treatment))));
    }
    return out;
}

dr::StillKey keyAt(double t) {
    dr::StillKey k;
    k.eye = {1.0f, 2.0f, 3.0f};
    k.aim = {0.0f, 1.0f, 0.0f};
    k.fovDegrees = 50.0f;
    k.projectRevision = 4;
    k.sceneRevision = 2;
    k.time = t;
    k.canvasWidth = 3600;
    k.canvasHeight = 1914;
    k.draft = true;
    return k;
}

us::JobEntry jobEntry(const std::string& id, api::JobState state, const std::string& phase, double progress,
                      const std::string& error = {}) {
    us::JobEntry e;
    e.job.id = id;
    e.job.tool = "render.capture";
    e.job.kind = "capture";
    e.job.state = state;
    e.job.phase = phase;
    e.job.progress = progress;
    e.job.errorMessage = error;
    return e;
}

api::CallResult accepted(const std::string& job, const std::string& path) {
    api::CallResult r;
    r.success = true;
    r.result = json{{"job", job}, {"path", path}, {"state", "queued"}, {"kind", "capture"}};
    return r;
}

} // namespace

// ---- D2-1: switch to Draft, the badge lists exactly the engine's rows -----------------------------------------------

TEST_CASE("D2-1: the badge lists exactly the engine's rows, in the engine's order, with the clock",
          "[ui][draft][d2]") {
    Studio s;
    s.ready();
    CHECK_FALSE(s.model->report().draft);
    CHECK(dr::badgeSegments(s.model->report()).empty()); // no badge in Full

    s.model->setMode(true);
    REQUIRE(s.frameUntil([&] { return s.model->report().draft; }));
    REQUIRE(s.view.applied >= 1);

    const dr::Report& r = s.model->report();
    const std::vector<std::string> expected = rowSegments(s.view);
    REQUIRE(expected.size() == 4);
    REQUIRE(r.rows.size() == expected.size());
    const std::vector<std::string> segments = dr::badgeSegments(r);
    REQUIRE(segments.size() == expected.size() + 2);
    CHECK(segments.front() == "DRAFT");
    for (std::size_t i = 0; i < expected.size(); ++i) {
        CHECK(segments[i + 1] == expected[i]); // verbatim: the UI adds no words of its own
    }
    CHECK(segments.back() == "Clock: frozen");
    CHECK(dr::badgeText(r) ==
          "DRAFT \xC2\xB7 Clouds: flat cloud layer \xC2\xB7 Shadows: reduced \xC2\xB7 Crowd: reduced \xC2\xB7 "
          "Motion blur and DoF: hidden \xC2\xB7 Clock: frozen");
    // The row's detail is the tooltip, not part of the chip.
    CHECK(dr::rowTooltip(*r.row("shadows")) == "1 cascade, 1024");
    // Every declared feature has a popover row, with the treatments it supports.
    REQUIRE(r.declared.size() == 4);
    CHECK(r.declared[0].supported == std::vector<std::string>{"full", "reduced", "standin"});
    CHECK(r.treatmentOf("clouds") == "standin");
    CHECK(s.store.workspace.project.view == ui::studio::ViewChoice::Draft);
}

TEST_CASE("Layers: only the scene's hideable features are listed, each on unless it was turned off", "[ui][draft][layers]") {
    const json j = {{"mode", "full"},
                    {"present", {"clouds", "volume", "crowd", "water"}},
                    {"hidden", {"clouds"}},
                    {"declared",
                     {{{"feature", "clouds"}, {"label", "Cloud layer"}, {"default", "reduced"}, {"supported", {"full", "reduced", "hidden"}}},
                      {{"feature", "volume"}, {"label", "Volumetric fog"}, {"default", "reduced"}, {"supported", {"full", "reduced", "hidden"}}},
                      {{"feature", "crowd"}, {"label", "Crowd"}, {"default", "reduced"}, {"supported", {"full", "reduced"}}},
                      {{"feature", "shadows"}, {"label", "Shadows"}, {"default", "reduced"}, {"supported", {"full", "reduced", "hidden"}}},
                      {{"feature", "water"}, {"label", "Water"}, {"default", "full"}, {"supported", {"full", "hidden"}}}}}};
    const dr::Report report = dr::parseReport(j);
    const std::vector<dr::Layer> layers = dr::layerList(report);
    REQUIRE(layers.size() == 3); // crowd cannot be hidden, shadows are not in the scene
    CHECK(layers[0].feature == "clouds");
    CHECK_FALSE(layers[0].on);
    CHECK(layers[1].feature == "volume");
    CHECK(layers[1].label == "Fog");
    CHECK(layers[1].on);
    CHECK(layers[2].feature == "water");
    CHECK(dr::layersTitle(report) == "Layers (1 off)");
    CHECK(dr::layersTitle(dr::parseReport(json::object())) == "Layers");
}

TEST_CASE("D2-1: an override from the popover goes through view.set_mode and changes the badge row",
          "[ui][draft][d2]") {
    Studio s;
    s.ready();
    s.model->setMode(true);
    REQUIRE(s.frameUntil([&] { return s.model->report().draft; }));
    s.model->setOverride("clouds", "reduced");
    REQUIRE(s.frameUntil([&] { return s.model->report().treatmentOf("clouds") == "reduced"; }));
    CHECK(dr::badgeSegments(s.model->report())[1] == "Clouds: reduced");
    // Full from the switch: the badge is gone, the project is untouched.
    const auto before = s.engine.revisions();
    s.model->setMode(false);
    REQUIRE(s.frameUntil([&] { return !s.model->report().draft; }));
    CHECK(dr::badgeSegments(s.model->report()).empty());
    CHECK(s.engine.revisions() == before);
}

TEST_CASE("D2: steady state reads view.get_state once a frame and nothing else", "[ui][draft][d2][reads]") {
    Studio s;
    s.ready();
    for (int i = 0; i < 30; ++i) {
        s.frame(); // let the poller's first waves settle
    }
    std::map<std::string, std::size_t> total;
    for (int i = 0; i < 100; ++i) {
        s.frame();
        for (const auto& [tool, n] : s.client->lastFrame().callsPerTool) {
            if (tool != "session.info") {
                total[tool] += n;
            }
        }
    }
    INFO("calls over 100 frames");
    CHECK(total.count("view.get_state") == 1);
    CHECK(total["view.get_state"] <= 101);
    CHECK(total["view.get_state"] >= 50); // read on (nearly) every frame: the switch must be current
    CHECK(total.size() == 1);             // and no other tool
}

// ---- the switch ------------------------------------------------------------------------------------------------------

TEST_CASE("The switch: absent in Live, disabled with a reason while an audience watches, never blocks Full",
          "[ui][draft][d2]") {
    dr::SwitchFacts f;
    f.projectOpen = true;
    f.setModeGate = us::Gate::ok();
    CHECK(dr::switchView(f).state == dr::SwitchState::Enabled);

    f.workspaceHasSwitch = false; // Live
    CHECK(dr::switchView(f).state == dr::SwitchState::Absent);
    f.workspaceHasSwitch = true;

    f.setModeGate = {us::GateState::Hidden, "no viewport", {}}; // a host with no viewport
    CHECK(dr::switchView(f).state == dr::SwitchState::Absent);

    f.setModeGate = us::Gate::ok();
    f.showActive = true;
    f.showReasons = {"output"};
    const dr::SwitchView v = dr::switchView(f);
    CHECK(v.state == dr::SwitchState::Disabled);
    CHECK(v.reason.find("audience") != std::string::npos);
    CHECK(v.reason.find("output") != std::string::npos);

    f.setModeGate = {us::GateState::Disabled, "the viewport has no renderer yet", "when the project is open"};
    f.showActive = false;
    f.draft = true;
    const dr::SwitchView d = dr::switchView(f);
    CHECK(d.state == dr::SwitchState::Disabled);
    CHECK(d.canLeaveDraft); // Full is always accepted
}

// ---- D2-4: open an output ----------------------------------------------------------------------------------------

TEST_CASE("D2-4: opening an output in Draft disables the switch and the chip reads FULL · output open",
          "[ui][draft][d2]") {
    Studio s;
    s.ready();
    s.model->setMode(true);
    REQUIRE(s.frameUntil([&] { return s.model->report().draft; }));
    CHECK_FALSE(s.model->forcedChip().text());

    s.show.outputsOpen = 1; // an output window opens: the engine forces Full and reports why
    REQUIRE(s.frameUntil([&] { return !s.model->report().draft && s.store.show.active; }));
    REQUIRE(s.model->report().reason);
    CHECK(*s.model->report().reason == "output open");
    REQUIRE(s.model->forcedChip().text());
    CHECK(*s.model->forcedChip().text() == "FULL \xC2\xB7 output open");
    const dr::SwitchView v = dr::switchView(s.model->switchFacts());
    CHECK(v.state == dr::SwitchState::Disabled);
    CHECK_FALSE(v.reason.empty());
    CHECK(s.store.workspace.project.view == ui::studio::ViewChoice::Full);

    // Asking for Draft now is refused with the engine's own text, and not retried.
    const int applied = s.view.applied;
    s.model->setMode(true);
    for (int i = 0; i < 20; ++i) {
        s.frame();
    }
    CHECK(s.view.applied == applied);
    CHECK_FALSE(s.model->switchNote().empty());
    CHECK(s.model->switchNote().find("audience") != std::string::npos);
    CHECK_FALSE(s.model->report().draft);

    // Closing the output: the chip stays for five seconds, then goes; the switch is enabled again.
    s.show.outputsOpen = 0;
    REQUIRE(s.frameUntil([&] { return !s.store.show.active; }));
    CHECK(s.model->forcedChip().text());
    for (int i = 0; i < 400; ++i) {
        s.frame(ms{16}); // 6.4 s
    }
    CHECK_FALSE(s.model->forcedChip().text());
    CHECK(dr::switchView(s.model->switchFacts()).state == dr::SwitchState::Enabled);
}

TEST_CASE("The forced chip names each audience, and clears when Draft is asked for again", "[ui][draft][d2]") {
    dr::ForcedChip chip;
    const auto t0 = std::chrono::steady_clock::time_point{} + std::chrono::hours{1};
    dr::Report full;
    full.known = true;
    full.reason = "share open";
    chip.update(full, true, t0);
    REQUIRE(chip.text());
    CHECK(*chip.text() == "FULL \xC2\xB7 share open");
    full.reason = "performance mode";
    chip.update(full, true, t0);
    CHECK(*chip.text() == "FULL \xC2\xB7 performance mode");
    dr::Report draft;
    draft.known = true;
    draft.draft = true;
    chip.update(draft, false, t0);
    CHECK_FALSE(chip.text());
    // A plain Full the person asked for is no chip.
    dr::Report plain;
    plain.known = true;
    chip.update(plain, false, t0);
    CHECK_FALSE(chip.text());
}

// ---- D2-2 and D2-3: Render this view, and the staleness rule ----------------------------------------------------------

TEST_CASE("D2-2: Render this view submits the viewport camera at Full, shows the load and the render, and the still "
          "is marked FULL · offline path",
          "[ui][draft][d2]") {
    const fs::path folder = fs::temp_directory_path() / ("avgen-draft-capture-" + std::to_string(::getpid()));
    fs::remove_all(folder);
    dr::ViewCapture cap;
    const dr::StillKey key = keyAt(12.5);

    const auto args = cap.begin(key, folder, 7);
    REQUIRE(args);
    CHECK(cap.phase() == dr::ViewCapture::Phase::Submitting);
    CHECK((*args)["camera"] == "viewport");
    CHECK((*args)["view"] == "full");
    CHECK((*args)["history"] == "seek");
    CHECK((*args)["time"].get<double>() == 12.5);
    CHECK((*args)["width"] == 1920); // the canvas's aspect, 1920 on the long edge
    CHECK((*args)["height"] == 1021);
    CHECK((*args)["path"].get<std::string>().rfind("renders/view/", 0) == 0);
    CHECK(fs::is_directory(folder / "renders" / "view"));
    CHECK_FALSE(cap.begin(key, folder, 7)); // one at a time

    const fs::path file = folder / (*args)["path"].get<std::string>();
    cap.submitted(accepted("job-1", file.string()));
    REQUIRE(cap.phase() == dr::ViewCapture::Phase::Running);
    CHECK(cap.jobId() == "job-1");

    const auto t0 = std::chrono::steady_clock::time_point{} + std::chrono::hours{1};
    std::vector<us::JobEntry> jobs{jobEntry("job-1", api::JobState::Preparing, "loading the project snapshot", 0.41)};
    cap.update(jobs, key, 7, t0);
    CHECK(cap.progressText() == "Rendering full frame \xC2\xB7 loading the project snapshot 41%");
    jobs[0] = jobEntry("job-1", api::JobState::Running, "waiting for the GPU lock", 0.0);
    cap.update(jobs, key, 7, t0);
    CHECK(cap.progressText() == "Full frame: waiting for the GPU lock"); // a state, not a failure
    jobs[0] = jobEntry("job-1", api::JobState::Running, "rendering", 0.6);
    cap.update(jobs, key, 7, t0);
    CHECK(cap.progressText() == "Rendering full frame \xC2\xB7 rendering 60%");
    CHECK(cap.still() == nullptr);

    jobs[0] = jobEntry("job-1", api::JobState::Succeeded, "succeeded", 1.0);
    cap.update(jobs, key, 7, t0 + std::chrono::seconds(1));
    REQUIRE(cap.phase() == dr::ViewCapture::Phase::Ready);
    REQUIRE(cap.still());
    CHECK(cap.still()->file == file);
    CHECK(dr::stillChipText(std::chrono::seconds(14)) == "FULL \xC2\xB7 offline path \xC2\xB7 14 s ago");
    fs::remove_all(folder);
}

TEST_CASE("D2-3: moving the camera drops the still, and the file stays in the results", "[ui][draft][d2]") {
    const fs::path folder = fs::temp_directory_path() / ("avgen-draft-drop-" + std::to_string(::getpid()));
    fs::remove_all(folder);
    dr::ViewCapture cap;
    const dr::StillKey key = keyAt(3.0);
    const auto args = cap.begin(key, folder, 1);
    REQUIRE(args);
    const fs::path file = folder / (*args)["path"].get<std::string>();
    {
        std::ofstream(file) << "png";
    }
    cap.submitted(accepted("j", file.string()));
    const auto t0 = std::chrono::steady_clock::time_point{} + std::chrono::hours{1};
    std::vector<us::JobEntry> jobs{jobEntry("j", api::JobState::Succeeded, "succeeded", 1.0)};
    cap.update(jobs, key, 1, t0);
    REQUIRE(cap.still());

    // Nothing moved: it stays, frame after frame.
    for (int i = 0; i < 10; ++i) {
        cap.update(jobs, key, 1, t0);
    }
    REQUIRE(cap.still());

    // The camera moves by a hair under the epsilon: it stays. Over it: it is dropped (not dimmed).
    dr::StillKey nudge = key;
    nudge.eye[0] += 5e-5f;
    cap.update(jobs, nudge, 1, t0);
    CHECK(cap.still());
    nudge.eye[0] = key.eye[0] + 0.01f;
    cap.update(jobs, nudge, 1, t0);
    CHECK(cap.still() == nullptr);
    CHECK(cap.takeDropped());
    CHECK_FALSE(cap.takeDropped());
    // Not lost: the file is on disk, an output in Results (the last file is kept), and a card for it parses.
    REQUIRE(cap.lastFile());
    CHECK(*cap.lastFile() == file);
    CHECK(fs::exists(file));
    const json outputs{{"outputs", json::array({json{{"job", "j"},
                                                      {"kind", "capture"},
                                                      {"manifest", (folder / "m.json").string()},
                                                      {"files", json::array({json{{"path", file.string()},
                                                                                    {"present", true}}})},
                                                      {"provenance", json{{"render", json{{"view", "full"}, {"tier", "offline"},
                                                                                           {"history", "seek"}}}}}}})}};
    const auto cards = ui::workspace::parseOutputs(outputs);
    REQUIRE(cards.size() == 1);
    CHECK(cards[0].image == file.string());
    CHECK_FALSE(cards[0].isFinal.has_value());
    fs::remove_all(folder);
}

TEST_CASE("The still's key: each part of the view that changes drops it, and only those", "[ui][draft][d2]") {
    const dr::StillKey base = keyAt(5.0);
    CHECK_FALSE(dr::stillStale(base, base));
    auto changed = [&](auto edit) {
        dr::StillKey k = base;
        edit(k);
        return dr::keyDifference(base, k);
    };
    CHECK(changed([](dr::StillKey& k) { k.eye[1] += 0.001f; }) == "camera");
    CHECK(changed([](dr::StillKey& k) { k.aim[2] += 0.001f; }) == "camera");
    CHECK(changed([](dr::StillKey& k) { k.fovDegrees += 0.02f; }) == "camera");
    CHECK(changed([](dr::StillKey& k) { k.eye[0] += 5e-5f; }).empty());      // under 1e-4 m
    CHECK(changed([](dr::StillKey& k) { k.fovDegrees += 0.005f; }).empty()); // under 0.01 degrees
    CHECK(changed([](dr::StillKey& k) { k.projectRevision += 1; }) == "project");
    CHECK(changed([](dr::StillKey& k) { k.sceneRevision += 1; }) == "scene");
    CHECK(changed([](dr::StillKey& k) { k.time += 0.04; }) == "time");
    CHECK(changed([](dr::StillKey& k) { k.canvasWidth = 1920; }) == "canvas size");
    CHECK(changed([](dr::StillKey& k) { k.draft = false; }) == "view mode");
}

TEST_CASE("Render this view: a view that changed while it ran gets no overlay, a failure shows its text, a cancel is quiet",
          "[ui][draft][d2]") {
    const fs::path folder = fs::temp_directory_path() / ("avgen-draft-late-" + std::to_string(::getpid()));
    const auto t0 = std::chrono::steady_clock::time_point{} + std::chrono::hours{1};
    {
        dr::ViewCapture cap;
        const dr::StillKey key = keyAt(1.0);
        const auto args = cap.begin(key, folder, 1);
        REQUIRE(args);
        cap.submitted(accepted("late", (folder / (*args)["path"].get<std::string>()).string()));
        dr::StillKey moved = key;
        moved.aim[0] += 1.0f;
        std::vector<us::JobEntry> jobs{jobEntry("late", api::JobState::Running, "rendering", 0.5)};
        cap.update(jobs, moved, 1, t0); // the camera moved while it ran
        jobs[0] = jobEntry("late", api::JobState::Succeeded, "succeeded", 1.0);
        cap.update(jobs, moved, 1, t0);
        CHECK(cap.phase() == dr::ViewCapture::Phase::Late);
        CHECK(cap.still() == nullptr);
        CHECK(cap.takeNote().find("Results") != std::string::npos);
        CHECK(cap.lastFile());
    }
    {
        dr::ViewCapture cap;
        const dr::StillKey key = keyAt(1.0);
        REQUIRE(cap.begin(key, folder, 1));
        api::CallResult refused;
        refused.success = false;
        ai::ToolError e;
        e.code = ai::ToolErrorCode::Busy;
        e.message = "a show is running";
        e.recovery = "try again when it ends";
        refused.error = e;
        cap.submitted(refused);
        CHECK(cap.phase() == dr::ViewCapture::Phase::Failed);
        CHECK(cap.takeNote() == "a show is running try again when it ends");
        CHECK(cap.lastFile() == std::nullopt);
    }
    {
        dr::ViewCapture cap;
        const dr::StillKey key = keyAt(1.0);
        const auto args = cap.begin(key, folder, 1);
        cap.submitted(accepted("c", (folder / (*args)["path"].get<std::string>()).string()));
        std::vector<us::JobEntry> jobs{jobEntry("c", api::JobState::Cancelled, "cancelled", 0.2)};
        cap.update(jobs, key, 1, t0);
        CHECK(cap.phase() == dr::ViewCapture::Phase::Idle);
        CHECK(cap.takeNote().empty());
    }
    fs::remove_all(folder);
}

TEST_CASE("Render this view's button: the gate says why not, and the still's size follows the canvas",
          "[ui][draft][d2]") {
    dr::CaptureFacts f;
    f.projectOpen = true;
    f.folderKnown = true;
    f.captureGate = us::Gate::ok();
    CHECK(dr::captureGate(f).enabled());
    f.running = true;
    CHECK(dr::captureGate(f).state == us::GateState::Busy);
    f.running = false;
    f.showActive = true;
    CHECK(dr::captureGate(f).state == us::GateState::Busy);
    f.showActive = false;
    f.folderKnown = false;
    CHECK(dr::captureGate(f).state == us::GateState::Disabled);
    f.folderKnown = true;
    f.captureGate = {us::GateState::Hidden, "", {}};
    CHECK_FALSE(dr::captureGate(f).visible());

    CHECK(dr::stillSize(3600, 1914) == std::pair<int, int>{1920, 1021});
    CHECK(dr::stillSize(1280, 720) == std::pair<int, int>{1280, 720}); // never larger than the canvas
    CHECK(dr::stillSize(1000, 2000) == std::pair<int, int>{960, 1920}); // portrait: the long edge is the height
}

// ---- the particle pre-roll badge ----------------------------------------------------------------------------------------

TEST_CASE("The particle pre-roll badge appears after a scrub on a scene with particles, settles under playback, and "
          "is absent without particles",
          "[ui][draft][d2][particles]") {
    dr::ParticleSettle badge;
    CHECK_FALSE(badge.showing());
    badge.scrubbed(40.0, 0.0); // a scene with no particles: no badge
    CHECK_FALSE(badge.showing());

    badge.scrubbed(40.0, 6.0);
    CHECK(badge.showing());
    CHECK(badge.text(false) == "Particles may differ from the render");
    for (int i = 0; i < 100; ++i) {
        badge.update(false, 0.016); // parked: nothing is refilled
    }
    CHECK(badge.showing());
    CHECK(badge.text(true) == "Particles settling");
    for (int i = 0; i < 300; ++i) {
        badge.update(true, 0.016); // 4.8 s of playback
    }
    CHECK(badge.showing());
    for (int i = 0; i < 100; ++i) {
        badge.update(true, 0.016); // 6.4 s: the longest lifetime is covered
    }
    CHECK_FALSE(badge.showing());
    // Another scrub starts it again.
    badge.scrubbed(10.0, 6.0);
    CHECK(badge.showing());
}

// ---- Create's Draft quick-look label --------------------------------------------------------------------------------------

TEST_CASE("Create labels each result Final or Preview as output.list says it", "[ui][draft][d2][verdict]") {
    const auto output = [](const std::string& job, json final, json reasons) {
        return json{{"job", job},
                    {"final", std::move(final)},
                    {"previewReasons", std::move(reasons)},
                    {"kind", "capture"},
                    {"manifest", "/tmp/" + job + ".json"},
                    {"files", json::array({json{{"path", "/tmp/" + job + ".png"}, {"present", true}}})}};
    };
    const json outputs{{"outputs",
                        json::array({output("d1", false, {"Draft view"}), output("d2", false, {"lower quality", "small picture"}),
                                     output("f1", true, json::array()), output("old", nullptr, json::array())})}};
    auto cards = ui::workspace::parseOutputs(outputs);
    REQUIRE(cards.size() == 4);
    CHECK(ui::workspace::finalLabel(cards[0]) == "Preview: Draft view");
    CHECK(ui::workspace::finalLabel(cards[1]) == "Preview: lower quality, small picture");
    CHECK(ui::workspace::finalLabel(cards[1], true) == "Preview: lower quality +1");
    CHECK(ui::workspace::finalLabel(cards[2]) == "Final");
    CHECK(ui::workspace::finalLabel(cards[3]).empty()); // an older record does not say
    CHECK_FALSE(cards[3].isFinal.has_value());
    CHECK(ui::workspace::cardNote(cards[0]).empty()); // its label says it, not its name
    // What the clean-up kept of a Final is not one.
    json tidied = output("t", true, json::array());
    tidied["files"][0]["present"] = false;
    tidied["files"][0]["smallCopies"] = {"/tmp/t.small.jpg"};
    cards = ui::workspace::parseOutputs(json{{"outputs", json::array({tidied})}});
    REQUIRE(cards.size() == 1);
    CHECK(ui::workspace::finalLabel(cards[0]) == "Preview: small copy");
    CHECK(ui::workspace::cardNote(cards[0]).empty());
}

// ---- the held frame (U-11) -----------------------------------------------------------------------------------------------

namespace {
dr::HeldFrameFacts parkedDraft() {
    dr::HeldFrameFacts f;
    f.draft = true;
    f.parked = true;
    f.frozen = true;
    f.eye = {1, 2, 3};
    f.aim = {0, 1, 0};
    f.fovDegrees = 50.0f;
    f.projectRevision = 3;
    f.sceneRevision = 2;
    f.canvasWidth = 3600;
    f.canvasHeight = 1914;
    return f;
}
} // namespace

TEST_CASE("The held frame: Draft, parked, frozen and unchanged for a few frames is held; anything that changes the "
          "picture draws",
          "[ui][draft][d2][held]") {
    dr::HeldFrame held;
    const dr::HeldFrameFacts f = parkedDraft();
    int heldNow = 0;
    for (int i = 0; i < 30; ++i) {
        heldNow += held.hold(f) ? 1 : 0;
    }
    CHECK(held.drawn() == dr::HeldFrame::kSettle); // the settle frames are drawn
    CHECK(heldNow == 30 - dr::HeldFrame::kSettle);
    CHECK(held.held() == static_cast<std::uint64_t>(heldNow));

    // Each of these draws, and holding resumes only after the settle frames again.
    const auto draws = [&](auto edit) {
        dr::HeldFrameFacts g = f;
        edit(g);
        return !held.hold(g);
    };
    CHECK(draws([](dr::HeldFrameFacts& g) { g.eye[0] += 0.001f; }));
    for (int i = 0; i < 20; ++i) { (void)held.hold(f); }
    CHECK(draws([](dr::HeldFrameFacts& g) { g.sceneRevision += 1; }));
    for (int i = 0; i < 20; ++i) { (void)held.hold(f); }
    CHECK(draws([](dr::HeldFrameFacts& g) { g.projectRevision += 1; }));
    for (int i = 0; i < 20; ++i) { (void)held.hold(f); }
    CHECK(draws([](dr::HeldFrameFacts& g) { g.selectionVersion += 1; }));
    for (int i = 0; i < 20; ++i) { (void)held.hold(f); }
    CHECK(draws([](dr::HeldFrameFacts& g) { g.viewVersion += 1; }));
    for (int i = 0; i < 40; ++i) { (void)held.hold(f); }
    CHECK(draws([](dr::HeldFrameFacts& g) { g.debugVersion += 1; }));
    for (int i = 0; i < 20; ++i) { (void)held.hold(f); }
    CHECK(draws([](dr::HeldFrameFacts& g) { g.canvasWidth = 1920; }));
    for (int i = 0; i < 20; ++i) { (void)held.hold(f); }
    CHECK(draws([](dr::HeldFrameFacts& g) { g.pointerBusy = true; }));
    CHECK(held.holding() == false);
}

TEST_CASE("The held frame is Draft's alone: Full, playing, an ambient clock, a job or live input always draw",
          "[ui][draft][d2][held]") {
    const auto neverHolds = [](auto edit) {
        dr::HeldFrame held;
        dr::HeldFrameFacts f = parkedDraft();
        edit(f);
        for (int i = 0; i < 50; ++i) {
            if (held.hold(f)) {
                return false;
            }
        }
        return held.held() == 0 && held.drawn() == 50;
    };
    CHECK(neverHolds([](dr::HeldFrameFacts& f) { f.draft = false; }));
    CHECK(neverHolds([](dr::HeldFrameFacts& f) { f.parked = false; }));
    CHECK(neverHolds([](dr::HeldFrameFacts& f) { f.frozen = false; }));
    CHECK(neverHolds([](dr::HeldFrameFacts& f) { f.jobInLoop = true; }));
    CHECK(neverHolds([](dr::HeldFrameFacts& f) { f.liveInput = true; }));
}
