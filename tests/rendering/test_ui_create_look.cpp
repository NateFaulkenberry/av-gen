// Create with a project in it, drawn headless: two finished iterations, their results, notes, a drawing, a run at work and
// one that is held. The cases click real ImGui input; the hidden one takes pictures, in both themes:
// AVGEN_LOOK_DIR=<folder> avgen_render_tests '[.create-look]'. The pictures in it are made here.

#include "app/workspace_journal.hpp"
#include "rendering/create_studio.hpp"
#include "support/destructive_probe.hpp"
#include "ui/kit/image_cache.hpp"
#include "ui/kit/image_cache_gpu.hpp"
#include "ui/theme.hpp"

#include <algorithm>
#include <cmath>

using namespace avgen;
using testui::create::Studio;
namespace fs = std::filesystem;
namespace ws = avgen::ui::workspace;
using nlohmann::json;

namespace {

struct Flat final : ui::kit::TextureSink {
    std::uint64_t create(std::uint32_t, std::uint32_t) override { return 7; }
    void write(std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, const std::uint8_t*) override {}
};

// A lamp over hills, in one of a few colours.
void scene(const fs::path& file, int which, int w = 960, int h = 540) {
    static constexpr float kSky[][3] = {{0.36f, 0.20f, 0.52f}, {0.10f, 0.28f, 0.45f}, {0.55f, 0.26f, 0.36f}, {0.55f, 0.28f, 0.14f}, {0.16f, 0.36f, 0.42f}};
    static constexpr float kLamp[][3] = {{1.0f, 0.80f, 0.42f}, {0.98f, 0.60f, 0.24f}, {1.0f, 0.80f, 0.62f}, {1.0f, 0.86f, 0.62f}, {0.45f, 0.86f, 1.0f}};
    const auto& sky = kSky[which % 5];
    const auto& lamp = kLamp[which % 5];
    std::vector<std::uint8_t> rgba(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4, 255);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const float u = static_cast<float>(x) / static_cast<float>(w);
            const float v = static_cast<float>(y) / static_cast<float>(h);
            const float dx = (u - 0.55f) * 1.78f;
            const float dy = v - 0.5f;
            const float r = std::sqrt(dx * dx + dy * dy);
            float ground = 0.0f;
            for (int k = 0; k < 3; ++k) {
                const float f = static_cast<float>(k);
                if (v > 0.60f + 0.13f * f + 0.06f * std::sin(u * (7.0f + 3.0f * f) + 2.0f * f + static_cast<float>(which))) {
                    ground = 0.45f + 0.2f * f;
                }
            }
            for (int c = 0; c < 3; ++c) {
                float q = sky[c] * (0.35f + 0.75f * v) + lamp[c] * 0.55f * std::exp(-r * r * 9.0f);
                q = r < 0.07f ? lamp[c] : q;
                q *= 1.0f - ground;
                rgba[(static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)) * 4 + static_cast<std::size_t>(c)] =
                    static_cast<std::uint8_t>(std::clamp(q, 0.0f, 1.0f) * 255.0f);
            }
        }
    }
    REQUIRE(assets::writePng(file, w, h, rgba).has_value());
}

// A project with two finished iterations, six results and, when asked, two notes and a drawing.
json harbour(const fs::path& project, bool notes) {
    fs::create_directories(app::journalPath(project).parent_path());
    fs::create_directories(project / "renders");
    std::ofstream j(app::journalPath(project));
    const auto t0 = std::chrono::system_clock::now() - std::chrono::minutes(50);
    const char* asks[] = {"Make a harbour at night: cranes, wet stone, one warm lamp low on the water.",
                          "The lamp is too sharp. Spread it, and let the fog breathe with the bass."};
    const char* answers[] = {"The harbour is in. The lamp sits low on the right, and the water answers the bass.",
                             "The lamp is wider now and has no hard edge.\n\n- The fog thickens on each bass note and falls back over half a "
                             "second.\n- The far cranes stay readable through it.\n\nHave a look at **night-harbour-wide**. The reflections may "
                             "now be a little strong."};
    const char* names[] = {"night-harbour", "quay-study", "lamp-reference", "night-harbour-wide", "night-harbour-sketch", "camera-path"};
    json rows = json::array();
    for (int i = 1; i <= 2; ++i) {
        const std::string at = app::journalTime(t0 + std::chrono::minutes((i - 1) * 15));
        const std::string end = app::journalTime(t0 + std::chrono::minutes((i - 1) * 15 + 9));
        const std::string id = fmt::format("s-look/task-{}", i);
        app::JournalIteration it;
        it.id = id;
        it.n = i;
        it.request = asks[i - 1];
        it.at = at;
        j << app::iterationRecord(it).dump() << '\n';
        app::JournalMessage m;
        m.id = ws::personMessageId(id, 1);
        m.iteration = id;
        m.role = "person";
        m.text = asks[i - 1];
        m.at = at;
        j << app::messageRecord(m).dump() << '\n';
        app::JournalDelegation d;
        d.id = id + "/toolu_1";
        d.iteration = id;
        d.agent = i == 1 ? "art" : "engine";
        d.description = i == 1 ? "Model the cranes and the quay" : "Tie the fog to the bass";
        d.state = "completed";
        d.endedAt = i == 1 ? 94.0 : 48.0;
        d.toolCalls = i == 1 ? 12 : 9;
        d.tokens = i == 1 ? 18000 : 11000;
        d.at = end;
        j << app::delegationRecord(d).dump() << '\n';
        app::JournalOutcome o;
        o.iteration = id;
        o.state = "completed";
        o.summary = answers[i - 1];
        o.toolCalls = i == 1 ? 18 : 12;
        o.changedTargets = {"fog.density", "lights.lamp"};
        o.affected = {{"nodes", {{"changed", {"lamp", "crane-a", "crane-b"}}}},
                      {"parameters", {{"changed", {"scene/fogDensity", "lights/lamp/radius"}}}},
                      {"routes", {{"added", json::array({{{"source", "bass"}, {"target", "scene/fogDensity"}}})}}}};
        o.byAgent = {{"avgen", {{"toolCalls", 3}, {"tokens", {{"in", 6200}, {"out", 900}}}, {"seconds", 120.0}}},
                     {"engine", {{"toolCalls", 9}, {"tokens", {{"in", 10000}, {"out", 1000}}}, {"seconds", 48.0}}}};
        o.at = end;
        j << app::outcomeRecord(o).dump() << '\n';
        app::JournalMessage r;
        r.id = ws::orchestratorMessageId(id);
        r.iteration = id;
        r.role = "orchestrator";
        r.text = answers[i - 1];
        r.at = end;
        j << app::messageRecord(r).dump() << '\n';
        for (int n = 0; n < 3; ++n) {
            const int k = (i - 1) * 3 + n;
            const fs::path f = project / "renders" / (std::string(names[k]) + ".png");
            k == 2 ? scene(f, k, 540, 540) : scene(f, k); // one is square
            json row{{"job", fmt::format("job-{}", k)},
                     {"kind", "still"},
                     {"created", app::journalTime(t0 + std::chrono::minutes((i - 1) * 15 + 8 - n))},
                     {"files", {{{"path", f.string()}, {"frame", 0}, {"present", true}}}}};
            if (n < 2) {
                row["final"] = n == 0;
                if (n == 1) {
                    row["previewReasons"] = {"small picture"};
                }
            }
            rows.push_back(row);
        }
    }
    for (int n = 0; notes && n < 3; ++n) {
        app::JournalNote note;
        note.id = fmt::format("s-look/n{}", n);
        note.kind = n == 0 ? "pin" : n == 1 ? "region" : "drawing";
        note.text = n == 0 ? "This lamp is still a bit too white" : n == 1 ? "More mist along this edge" : "";
        note.source = "result";
        note.outputJob = "job-3";
        note.outputFile = (project / "renders" / "night-harbour-wide.png").string();
        note.x = n == 0 ? 0.56 : 0.12;
        note.y = n == 0 ? 0.52 : 0.66;
        note.x2 = 0.40;
        note.y2 = 0.86;
        if (n == 2) {
            note.shape = "arrow";
            note.points = {0.80f, 0.25f, 0.66f, 0.40f};
        }
        note.at = app::journalTime(std::chrono::system_clock::now());
        j << app::noteRecord(note).dump() << '\n';
    }
    return {{"outputs", rows}};
}

struct Page {
    Studio s;
    std::optional<ui::kit::ImageCache> small;
    std::optional<ui::kit::ImageCache> big;
    fs::path project;
    bool show = false;

    static api::SessionOptions options() {
        api::SessionOptions o = ai::studioSessionOptions();
        o.extraTools.push_back(testsupport::destructiveProbeTool());
        return o;
    }
    explicit Page(ImVec2 size = ImVec2(1440.0f, 800.0f), std::optional<bool> picture = std::nullopt, bool notes = true) : s(options()) {
        ImGui::GetIO().DisplaySize = size;
        if (picture) {
            s.look.open(*picture);
            small.emplace(ui::kit::makeGpuTextureSink(s.look.context()));
            big.emplace(ui::kit::makeGpuTextureSink(s.look.context()));
        } else {
            small.emplace(std::make_unique<Flat>());
            big.emplace(std::make_unique<Flat>());
        }
        s.create.images = &*small;
        s.create.viewerImages = &*big;
        project = s.root / "Night Harbour.avgen";
        fs::create_directories(project);
        const json rows = harbour(project, notes);
        (void)s.store.applyInfo(testui::create::opened(project));
        s.frames(3);
        s.create.showOutputs(rows);
        s.frames(3);
        ws::pickA(s.create.viewer().state(), "job-3");
        settle();
    }
    ~Page() {
        s.create.images = nullptr;
        s.create.viewerImages = nullptr;
    }
    Page(const Page&) = delete;
    Page& operator=(const Page&) = delete;
    void settle(int n = 30) {
        for (int i = 0; i < n; ++i) {
            small->pump();
            big->pump();
            s.frame();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    void send(const char* words, std::vector<fake::Turn> turns) {
        s.claude.script(turns);
        REQUIRE(s.clickBox());
        s.type(words);
        s.key(ImGuiKey_Enter);
    }
    bool held() {
        for (int i = 0; i < 2000; ++i) {
            s.frame();
            const auto task = s.plane.currentTask();
            if (task && task->hold()) {
                settle();
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    }
    void away() {
        ImGui::GetIO().AddMousePosEvent(-1.0f, -1.0f);
        settle();
    }
};

void drag(Page& p, ImVec2 from, ImVec2 to) {
    ImGuiIO& io = ImGui::GetIO();
    io.AddMousePosEvent(from.x, from.y);
    p.s.frames(2);
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, true);
    p.s.frame();
    for (int i = 1; i <= 6; ++i) {
        const float k = static_cast<float>(i) / 6.0f;
        io.AddMousePosEvent(from.x + (to.x - from.x) * k, from.y + (to.y - from.y) * k);
        p.s.frame();
    }
    io.AddMouseButtonEvent(ImGuiMouseButton_Left, false);
    p.s.frames(3);
}

} // namespace

TEST_CASE("Create: the pencil button draws on the picture until it is pressed again", "[ui][create][pencil][real-input]") {
    Page p(ImVec2(1440.0f, 800.0f), std::nullopt, false);
    const ws::ViewRect pen = p.s.create.viewer().pencilRect();
    REQUIRE(pen.w > 0.0f);
    const auto press = [&] {
        ImGui::GetIO().AddMousePosEvent(pen.x + pen.w * 0.5f, pen.y + pen.h * 0.5f);
        p.s.frames(2);
        p.s.press();
    };
    const ws::ViewRect q = p.s.create.viewer().panes().front().image;
    const ImVec2 from(q.x + q.w * 0.3f, q.y + q.h * 0.5f);
    const ImVec2 to(q.x + q.w * 0.6f, q.y + q.h * 0.6f);
    press();
    drag(p, from, to); // no key held
    CHECK(p.s.create.model().notes().openDrawings().size() == 1);
    press();
    drag(p, from, to);
    CHECK(p.s.create.model().notes().openDrawings().size() == 1);
}

TEST_CASE("Create: a note's icons act, and the list says how many notes go", "[ui][create][notes][real-input]") {
    Page p;
    std::string opened;
    p.s.create.openInInspect = [&](const ui::edit::EditorTarget&) { opened = "yes"; };
    p.s.create.selectedNode = [] { return std::string("lamp"); };
    p.s.create.nodeExists = [](const std::string& n) { return n == "lamp"; };
    p.settle(3);
    CHECK(p.s.create.notes().listHeight(400.0f) > 90.0f);
    REQUIRE(p.s.click("Snap to selected", "s-look/n0"));
    const auto snapped = [&] {
        const auto live = p.s.create.model().notes().live();
        return std::count_if(live.begin(), live.end(), [](const auto* n) { return n->node == "lamp"; });
    };
    CHECK(snapped() == 1);
    REQUIRE(p.s.click("Unsnap", "s-look/n0"));
    CHECK(snapped() == 0);
    const std::size_t before = p.s.create.model().notes().live().size();
    REQUIRE(p.s.click("Delete", "s-look/n2")); // the drawing
    CHECK(p.s.create.model().notes().live().size() == before - 1);
}

TEST_CASE("Create: pictures of the whole page", "[.create-look]") {
    const char* out = std::getenv("AVGEN_LOOK_DIR");
    REQUIRE(out != nullptr);
    const auto shot = [&](const char* name, bool light, ImVec2 size, const std::function<void(Page&)>& arrange) {
        Page p(size, light);
        arrange(p);
        p.away();
        p.s.look.save(fs::path(out) / fmt::format("{}{}.png", name, light ? "-light" : ""));
        p.show = false;
        p.s.plane.cancelCurrentTask();
    };
    const ImVec2 laptop(1440.0f, 800.0f);
    const auto compare = [](Page& p) {
        ws::pickB(p.s.create.viewer().state(), "job-4");
        ws::setMode(p.s.create.viewer().state(), ws::ViewMode::SideBySide);
    };
    for (const bool light : {false, true}) {
        shot("01-laptop", light, laptop, [](Page&) {});
        shot("02-side", light, laptop, compare);
        shot("03-wipe", light, laptop, [&](Page& p) {
            compare(p);
            ws::setMode(p.s.create.viewer().state(), ws::ViewMode::Wipe);
        });
        shot("05-details", light, laptop, [](Page& p) { p.s.create.openDetails(); });
        shot("08-held-show", light, laptop, [](Page& p) {
            p.s.plane.host().local().setShowState([&p] {
                api::ShowState st;
                if (p.show) {
                    st.active = true;
                    st.reasons = {api::ShowReason::Output};
                }
                return st;
            });
            p.show = true;
            p.send("Warm the horizon a little.", {fake::Turn{"Warming it.", {fake::Call{"c1", "parameter.set", json{{"path", "scene/brightness"}, {"value", 1.2}}}}}, fake::Turn{"Held."}});
            CHECK(p.held());
        });
    }
    shot("04-large", false, ImVec2(2560.0f, 1340.0f), [](Page&) {});
    shot("06-working", false, laptop, [](Page& p) {
        p.send("Warm the horizon a little.", {fake::Turn{"Slow.", {}, {}, {{"delayMs", 20000}}}});
        p.settle(20);
    });
    shot("07-expanded", false, laptop, [](Page& p) { p.s.create.expandDelegations(true); });
    shot("10-small-screen", false, ImVec2(1280.0f, 700.0f), [](Page&) {});
    shot("09-narrow", false, ImVec2(1000.0f, 700.0f), [](Page& p) { p.s.create.openDetails(); });
    for (const bool light : {false, true}) {
        Studio s;
        ImGui::GetIO().DisplaySize = laptop;
        s.look.open(light);
        s.create.showOutputs({{"outputs", json::array()}});
        ImGui::GetIO().AddMousePosEvent(-1.0f, -1.0f);
        s.frames(10);
        s.look.save(fs::path(out) / (light ? "00-new-project-light.png" : "00-new-project.png"));
    }
}
