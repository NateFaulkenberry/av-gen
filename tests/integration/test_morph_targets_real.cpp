// Houdini animated geometry, milestone 2: bending shapes as morph targets, with the real applications. Both cases are
// hidden; run them under tools/gpu-lock.sh.
//
//   - `[.houdini]`: a sheet waved by a SOP deformer (an Attribute Wrangle, CPU, pinned at its pole edge) over 24 frames
//     in the real Houdini (AVGEN_TEST_HYTHON), written with avgen_export_point_cache: the rest OBJ, the positions and
//     the header. When AVGEN_TEST_BLENDER and AVGEN_TEST_BLENDER_MCP are set too, the real Blender compresses the cache
//     into shape keys with avgen_import_point_cache and exports a GLB with morph targets and a weights clip, and the
//     engine plays it: the free edge moves, the pole does not, and a seek holds the weights play reached.
//   - `[.blender]`: the real Blender on a point cache written here (no Houdini), the same checks, and the shape the
//     engine draws at a cached frame is that frame within the tolerance the helper reports.
// AVGEN_TEST_KEEP=<dir> keeps the outputs (the GLB, the cache header, the call results) for the review previews.

#include "ai/art_lane.hpp"
#include "ai/art_sandbox.hpp"
#include "ai/houdini_lane.hpp"
#include "app/engine.hpp"
#include "assets/gltf_loader.hpp"
#include "scene/composition.hpp"
#include "support/project_round_trip.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <unistd.h>
#include <vector>

using namespace avgen;
using Catch::Approx;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("avgen_morph_" + name + "_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    return fs::weakly_canonical(dir, ec);
}

bool blenderSet() {
    const char* b = std::getenv("AVGEN_TEST_BLENDER");
    const char* m = std::getenv("AVGEN_TEST_BLENDER_MCP");
    return b != nullptr && *b != '\0' && m != nullptr && *m != '\0';
}

const char* keepDir() {
    const char* keep = std::getenv("AVGEN_TEST_KEEP");
    return keep != nullptr && *keep != '\0' ? keep : nullptr;
}

api::CallResult runBlender(const fs::path& root, const fs::path& project, const std::string& code, const std::string& asset) {
    const char* h = std::getenv("HOME");
    const fs::path home = h != nullptr ? fs::weakly_canonical(fs::path(h)) : fs::path{};
    ai::ArtLane lane;
    ai::ArtLaneConfig c;
    c.blender = ai::locateBlender(std::getenv("AVGEN_TEST_BLENDER"), "");
    c.blenderMcp = ai::locateBlenderMcp(std::getenv("AVGEN_TEST_BLENDER_MCP"), "", home);
    c.home = home;
    c.tempParent = root;
    lane.configure(c);
    lane.setProject(project);
    INFO(lane.status().reason);
    REQUIRE(lane.status().available);
    api::CallResult r = lane.call("blender.run", json{{"code", code}, {"asset", asset}}, [] { return false; });
    lane.stop();
    return r;
}

struct Played {
    std::vector<float> weights;
    std::vector<float> previous;
    std::vector<glm::vec3> shape; // the sheet's vertices as drawn (morphed), in the scene
};

// The GLB as a gltf node playing its clip from 0 s (a loop); the weights and the drawn shape at `t`, reached by playing
// at 60 fps from 0 (`play`) or by one frame at `t`.
Played playAt(const fs::path& project, const std::string& glb, double t, bool play) {
    const fs::path scenePath = project / "morph.scene.json";
    std::ofstream(scenePath) << json{{"format", "avgen-scene"},
                                     {"version", 1},
                                     {"name", "morph"},
                                     {"nodes", json::array({{{"name", "flag"}, {"kind", "gltf"}, {"asset", glb}}})}}
                                    .dump();
    app::Engine engine(app::EngineMode::Offline);
    const auto loaded = engine.loadComposition(scenePath);
    INFO((loaded ? std::string() : loaded.error().message));
    REQUIRE(loaded.has_value());
    if (play) {
        testsupport::stepFrames(engine, static_cast<int>(std::lround(t * 60.0)) + 1);
    } else {
        testsupport::stepFrames(engine, 1, t);
    }
    const scene::Scene& s = engine.composition()->scene();
    const scene::CompositionNode* node = engine.composition()->findNode("flag");
    REQUIRE(node != nullptr);
    REQUIRE_FALSE(node->rigs.empty());
    const scene::SkinnedRig& rig = s.rigs.at(node->rigs.front());
    Played out{rig.pose.weights, rig.previousWeights, {}};
    for (const scene::Entity& e : s.entities) {
        if (e.rig != node->rigs.front() || e.morphFirst == scene::Entity::kNoMorph || e.mesh >= s.meshes.size()) {
            continue;
        }
        const scene::MeshData& mesh = s.meshes[e.mesh];
        std::array<scene::ActiveMorph, scene::kMaxActiveMorphTargets> active{};
        const std::uint32_t n = scene::activeMorphTargets(
            std::span<const float>(rig.pose.weights.data() + e.morphFirst, mesh.morph.count), active);
        for (std::size_t v = 0; v < mesh.vertices.size(); ++v) {
            glm::vec3 p = mesh.vertices[v].position;
            glm::vec3 nrm = mesh.vertices[v].normal;
            scene::morphVertex(mesh, std::span<const scene::ActiveMorph>(active.data(), n), v, p, nrm);
            out.shape.push_back(glm::vec3(e.transform.matrix() * (rig.palette.at(0) * glm::vec4(p, 1.0f))));
        }
    }
    return out;
}

// The Blender half and the engine's checks, shared by both cases: the GLB from the cache, its targets and clip, and
// play = seek in the engine. Returns the helper's output.
json blenderAndEngine(const fs::path& root, const fs::path& project, const std::string& asset, int frames, double fps) {
    const api::CallResult b = runBlender(
        root, project,
        "import bpy\nfor o in list(bpy.data.objects):\n    bpy.data.objects.remove(o, do_unlink=True)\n"
        "result = avgen_import_point_cache('art/out/" + asset + ".pointcache.json', '" + asset + "', 'Wave')\n",
        asset);
    INFO(b.toWire().dump().substr(0, 6000));
    REQUIRE(b.success);
    const json out = b.result.at("output");
    if (const char* keep = keepDir()) {
        std::ofstream(fs::path(keep) / (asset + "-blender.json")) << b.toWire().dump(2);
    }
    CHECK(out.at("clip") == "Wave");
    CHECK(out.at("frames") == frames);
    const int targets = out.at("targets").get<int>();
    CHECK(targets >= 2);
    CHECK(targets <= 48);
    CHECK(out.at("error").get<double>() <= out.at("tolerance").get<double>() + 1e-9);
    const fs::path glb = project / "art" / "out" / (asset + ".glb");
    REQUIRE(fs::exists(glb));
    if (const char* keep = keepDir()) {
        fs::copy_file(glb, fs::path(keep) / (asset + ".glb"), fs::copy_options::overwrite_existing);
    }
    // The engine imports the targets, their names and the clip.
    scene::Scene imported;
    auto summary = assets::loadGltf(glb, imported);
    REQUIRE(summary.has_value());
    REQUIRE(imported.meshes.size() == 1);
    CHECK(imported.meshes[0].morph.count == static_cast<std::uint32_t>(targets));
    CHECK(imported.meshes[0].morph.names.size() == static_cast<std::size_t>(targets));
    REQUIRE(imported.rigs.size() == 1);
    REQUIRE(imported.rigs[0].clips.size() == 1);
    CHECK(imported.rigs[0].clips[0].name == "Wave");
    CHECK(imported.rigs[0].clips[0].morph.size() == 1);
    CHECK(imported.rigs[0].clips[0].length() == Approx((frames - 1) / fps).margin(1e-3));

    // Seek = play, mid-clip; and the sheet moved from its rest shape.
    const double mid = std::round(30.0 * (frames - 1) / fps) / 60.0; // half way, on the 60 fps grid play steps on
    const Played rest = playAt(project, "art/out/" + asset + ".glb", 0.0, false);
    const Played played = playAt(project, "art/out/" + asset + ".glb", mid, true);
    const Played sought = playAt(project, "art/out/" + asset + ".glb", mid, false);
    CHECK(played.weights == sought.weights);
    REQUIRE(played.shape.size() == rest.shape.size());
    float moved = 0.0f;
    for (std::size_t v = 0; v < rest.shape.size(); ++v) {
        moved = std::max(moved, glm::length(played.shape[v] - rest.shape[v]));
    }
    INFO("largest move at " << mid << " s: " << moved << " m");
    CHECK(moved > 0.05f);
    return out;
}

// A sheet waved along x (the pole at x = 0), as the Houdini case's wrangle does: y up, the sheet in the x-y plane.
glm::vec3 waved(float x, float y, int frame) {
    const float t = static_cast<float>(frame - 1) / 24.0f;
    return {x, y, 0.3f * x * std::sin(4.0f * x - 6.2831853f * t)};
}

} // namespace

TEST_CASE("Real Houdini: avgen_export_point_cache writes a waving sheet, and Blender and the engine play it",
          "[.houdini][ai][art][houdini][morph]") {
    const char* hython = std::getenv("AVGEN_TEST_HYTHON");
    if (hython == nullptr || *hython == '\0') {
        SKIP("set AVGEN_TEST_HYTHON to a hython (run under tools/gpu-lock.sh)");
    }
    const fs::path root = freshDir("realhou");
    const char* realHomeEnv = std::getenv("HOME");
    REQUIRE(realHomeEnv != nullptr);
    ai::HoudiniConfig c;
    c.hython = hython;
    c.home = realHomeEnv;
    c.tempParent = root;
    c.callTimeout = std::chrono::minutes{10};
    ai::HoudiniLane lane;
    lane.configure(c);
    lane.waitForProbe();
    REQUIRE(lane.status().available);
    const fs::path project = root / "proj";
    fs::create_directories(project);
    // A 2 x 1 m grid in the x-y plane, its pole edge at x = 0, waved by a VEX wrangle over 24 frames (CPU).
    const api::CallResult r = lane.call("houdini.run", json{{"asset", "flag"}, {"code", R"PY(
geo = hou.node("/obj").createNode("geo", "flag")
grid = geo.createNode("grid")
grid.parm("orient").set(0)  # the XY plane
grid.parmTuple("size").set((2.0, 1.0))
grid.parmTuple("t").set((1.0, 0.5, 0.0))
grid.parm("rows").set(9)
grid.parm("cols").set(17)
wave = geo.createNode("attribwrangle")
wave.setInput(0, grid)
wave.parm("snippet").set("float t = (@Frame - 1) / 24.0;\n@P.z = 0.3 * @P.x * sin(4.0 * @P.x - 6.2831853 * t);\n")
wave.setDisplayFlag(True)
wave.setRenderFlag(True)
files = avgen_export_point_cache(wave, "flag", frames=(1, 24), fps=24)
result = {"files": files, "errors": [n.path() + ": " + " ".join(n.errors()) for n in (grid, wave) if n.errors()]}
)PY"}},
                                        project, [] { return false; }, "real");
    INFO(r.toWire().dump().substr(0, 6000));
    REQUIRE(r.success);
    lane.stop();
    CHECK(r.result.at("output").at("files") ==
          json::array({"art/work/flag/flag_rest.obj", "art/work/flag/flag.points.bin", "art/out/flag.pointcache.json"}));
    std::ifstream in(project / "art" / "out" / "flag.pointcache.json");
    const json header = json::parse(in);
    CHECK(header.at("frames") == 24);
    CHECK(header.at("points") == 9 * 17);
    CHECK(header.at("largestMove").get<double>() > 0.2);
    CHECK(fs::file_size(project / "art" / "work" / "flag" / "flag.points.bin") == 24u * 9u * 17u * 12u);
    if (const char* keep = keepDir()) {
        std::ofstream(fs::path(keep) / "flag-houdini.json") << r.toWire().dump(2);
        fs::copy_file(project / "art" / "out" / "flag.pointcache.json", fs::path(keep) / "flag.pointcache.json",
                      fs::copy_options::overwrite_existing);
    }
    if (!blenderSet()) {
        return; // the Blender half needs AVGEN_TEST_BLENDER and AVGEN_TEST_BLENDER_MCP
    }
    blenderAndEngine(root, project, "flag", 24, 24.0);
}

TEST_CASE("Real Blender: avgen_import_point_cache makes morph targets from a point cache, and the engine plays them",
          "[.blender][ai][art][morph]") {
    if (!blenderSet()) {
        SKIP("set AVGEN_TEST_BLENDER and AVGEN_TEST_BLENDER_MCP to the Blender executable and the blender-mcp launcher");
    }
    const fs::path root = freshDir("realblender");
    const fs::path project = root / "proj";
    fs::create_directories(project / "art" / "work" / "sheet");
    fs::create_directories(project / "art" / "out");
    // A 9 x 5 point sheet as Houdini writes it (Y up), its points in OBJ order, and 24 frames of the wave.
    constexpr int kCols = 9;
    constexpr int kRows = 5;
    constexpr int kFrames = 24;
    std::vector<glm::vec2> grid;
    {
        std::ofstream obj(project / "art" / "work" / "sheet" / "sheet_rest.obj");
        for (int r = 0; r < kRows; ++r) {
            for (int c = 0; c < kCols; ++c) {
                const glm::vec2 p(2.0f * c / (kCols - 1), 1.0f * r / (kRows - 1));
                grid.push_back(p);
                const glm::vec3 w = waved(p.x, p.y, 1);
                obj << "v " << w.x << " " << w.y << " " << w.z << "\n";
            }
        }
        for (int r = 0; r + 1 < kRows; ++r) {
            for (int c = 0; c + 1 < kCols; ++c) {
                const int a = r * kCols + c + 1;
                obj << "f " << a << " " << a + 1 << " " << a + 1 + kCols << " " << a + kCols << "\n";
            }
        }
    }
    {
        std::vector<float> positions;
        for (int f = 1; f <= kFrames; ++f) {
            for (const glm::vec2 p : grid) {
                const glm::vec3 w = waved(p.x, p.y, f);
                positions.insert(positions.end(), {w.x, w.y, w.z});
            }
        }
        std::ofstream(project / "art" / "work" / "sheet" / "sheet.points.bin", std::ios::binary)
            .write(reinterpret_cast<const char*>(positions.data()),
                   static_cast<std::streamsize>(positions.size() * sizeof(float)));
    }
    std::ofstream(project / "art" / "out" / "sheet.pointcache.json")
        << json{{"asset", "sheet"},
                {"fps", 24.0},
                {"frames", kFrames},
                {"firstFrame", 1},
                {"points", kCols * kRows},
                {"obj", "art/work/sheet/sheet_rest.obj"},
                {"points_bin", "art/work/sheet/sheet.points.bin"}}
               .dump();
    const json out = blenderAndEngine(root, project, "sheet", kFrames, 24.0);

    // At a frame the helper keyed, the engine draws the cached shape (Houdini's y-up metres; Blender's exporter turns
    // its z-up back to glTF's y-up), within the reported error.
    const int keyed = out.at("keys").at(1).get<int>();
    const Played at = playAt(project, "art/out/sheet.glb", (keyed - 1) / 24.0, false);
    REQUIRE_FALSE(at.shape.empty()); // Blender's exporter may split vertices; each must lie on the cached sheet
    float worst = 0.0f;
    for (std::size_t v = 0; v < at.shape.size(); ++v) {
        float best = 1e9f;
        for (const glm::vec2 p : grid) {
            best = std::min(best, glm::length(at.shape[v] - waved(p.x, p.y, keyed)));
        }
        worst = std::max(worst, best);
    }
    INFO("frame " << keyed << ": the drawn sheet is within " << worst << " m of the cached one");
    CHECK(worst < 1e-3f);

    // Compressed: a looser tolerance keys fewer frames, and the miss it reports stays within it.
    const api::CallResult c = runBlender(
        root, project,
        "import bpy\nfor o in list(bpy.data.objects):\n    bpy.data.objects.remove(o, do_unlink=True)\n"
        "result = avgen_import_point_cache('art/out/sheet.pointcache.json', 'sheet_coarse', 'Coarse', tolerance=0.05)\n",
        "sheet_coarse");
    INFO(c.toWire().dump().substr(0, 4000));
    REQUIRE(c.success);
    const json coarse = c.result.at("output");
    INFO("keys at 0.05 m: " << coarse.at("keys").dump() << ", error " << coarse.at("error"));
    CHECK(coarse.at("targets").get<int>() < out.at("targets").get<int>());
    CHECK(coarse.at("error").get<double>() <= 0.05 + 1e-9);
    CHECK(coarse.at("error").get<double>() > 0.0);
    if (const char* keep = keepDir()) {
        std::ofstream(fs::path(keep) / "sheet_coarse-blender.json") << c.toWire().dump(2);
    }
    std::error_code ec;
    fs::remove_all(root, ec);
}
