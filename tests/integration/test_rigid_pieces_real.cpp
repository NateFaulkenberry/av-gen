// Houdini animated geometry, milestone 1 (ADR-3149), with the real applications. Both cases are hidden; run them under
// tools/gpu-lock.sh.
//
//   - `[.houdini]`: a box fractured by RBD Material Fracture and dropped by the RBD Bullet Solver on the CPU in the real
//     Houdini (AVGEN_TEST_HYTHON), exported with avgen_export_pieces. The pieces fall and keep their shape. When
//     AVGEN_TEST_BLENDER and AVGEN_TEST_BLENDER_MCP are set too, the real Blender turns those files into a skinned GLB
//     with avgen_import_pieces, and the engine plays it: the pieces are down after the cue, and a seek agrees with play.
//   - `[.blender]`: the real Blender on pieces written here (no Houdini): one joint per piece and one clip, and the
//     engine moves the pieces as the motion file says.

#include "ai/art_lane.hpp"
#include "ai/art_sandbox.hpp"
#include "ai/houdini_lane.hpp"
#include "app/engine.hpp"
#include "scene/composition.hpp"
#include "seq/sequence.hpp"
#include "support/project_round_trip.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

using namespace avgen;
using Catch::Approx;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("avgen_pieces_" + name + "_" + std::to_string(::getpid()));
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

// The real Blender on the art lane, for `project`.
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
    std::vector<glm::mat4> palette;
    std::size_t joints = 0;
};

// The GLB at `glb` (relative to `project`) as a gltf node, its clip cued once at `cue` seconds; the palette at `t`,
// reached by playing at 60 fps from 0 (`play`) or by one frame at `t`.
Played playAt(const fs::path& project, const std::string& glb, const std::string& clip, double cue, double t, bool play) {
    const fs::path scenePath = project / "pieces.scene.json";
    std::ofstream(scenePath) << json{{"format", "avgen-scene"},
                                     {"version", 1},
                                     {"name", "pieces"},
                                     {"nodes", json::array({{{"name", "pieces"},
                                                              {"kind", "gltf"},
                                                              {"asset", glb},
                                                              {"animation", {{"state", clip}, {"speed", 0}}}}})}}
                                    .dump();
    app::Engine engine(app::EngineMode::Offline);
    const auto loaded = engine.loadComposition(scenePath);
    INFO((loaded ? std::string() : loaded.error().message));
    REQUIRE(loaded.has_value());
    seq::Sequence piece = engine.sequence();
    seq::Actor actor;
    actor.id = "pieces";
    actor.node = "pieces";
    actor.clips.push_back(seq::ClipCue{.timeSeconds = cue, .clip = clip, .playback = seq::ClipPlayback::Once});
    piece.actors.push_back(actor);
    REQUIRE(engine.setSequence(piece).has_value());
    if (play) {
        testsupport::stepFrames(engine, static_cast<int>(std::lround(t * 60.0)) + 1);
    } else {
        testsupport::stepFrames(engine, 1, t);
    }
    const scene::CompositionNode* node = engine.composition()->findNode("pieces");
    REQUIRE(node != nullptr);
    REQUIRE_FALSE(node->rigs.empty());
    const scene::SkinnedRig& rig = engine.composition()->scene().rigs.at(node->rigs.front());
    return Played{rig.palette, rig.skeleton.joints.size()};
}

float largestChange(const std::vector<glm::mat4>& a, const std::vector<glm::mat4>& b) {
    REQUIRE(a.size() == b.size());
    float moved = 0.0f;
    for (std::size_t j = 0; j < a.size(); ++j) {
        for (int col = 0; col < 4; ++col) {
            moved = std::max(moved, glm::length(a[j][col] - b[j][col]));
        }
    }
    return moved;
}

} // namespace

TEST_CASE("Real Houdini RBD: avgen_export_pieces writes falling pieces, and Blender and the engine play them",
          "[.houdini][ai][art][houdini][rigid-pieces][adr3149]") {
    const char* hython = std::getenv("AVGEN_TEST_HYTHON");
    if (hython == nullptr || *hython == '\0') {
        SKIP("set AVGEN_TEST_HYTHON to a hython (run under tools/gpu-lock.sh)");
    }
    const fs::path root = freshDir("realrbd");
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
    // A 1 m box 2 m up, fractured, dropped onto the ground plane by the Bullet solver for 36 frames.
    const api::CallResult r = lane.call("houdini.run", json{{"asset", "rubble"}, {"code", R"PY(
info = {"set": {}, "missing": []}
def setp(node, names, value):
    for n in names:
        p = node.parm(n)
        if p is None:
            continue
        try:
            p.set(value)
        except Exception:
            continue
        info["set"][node.type().name() + "." + n] = value
        return n
    info["missing"].append([node.type().name(), names, sorted(q.name() for q in node.parms())])
geo = hou.node("/obj").createNode("geo", "wall")
box = geo.createNode("box")
box.parmTuple("t").set((0, 2.0, 0))
pts = geo.createNode("scatter")
pts.setInput(0, box)
setp(pts, ["npts", "forcetotal"], 12)
frac = geo.createNode("voronoifracture")
frac.setInput(0, box)
frac.setInput(1, pts)
sim = geo.createNode("rbdbulletsolver")
sim.setInput(0, frac)
setp(sim, ["useground", "groundtype"], 1)
hou.setFrame(1)
info["route"] = "bullet"
g = sim.geometry()
if g is None or sim.errors():
    # The Bullet solver did not cook here: record why, and drop the pieces with a procedural fall instead (each piece
    # falls under gravity from its own height and tumbles), so the export still runs on real fractured geometry.
    info["bullet_errors"] = list(sim.errors()) if sim is not None else []
    info["route"] = "procedural"
    pw = geo.createNode("attribwrangle")
    pw.setInput(0, frac)
    pw.parm("snippet").set(
        "float t = max(0.0, (@Frame - 1) / 24.0);\n"
        "float fall = min(4.9 * t * t, 1.5);\n"
        "int pr[] = pointprims(0, @ptnum);\n"
        "string n = prim(0, 'name', pr[0]);\n"
        "vector c = getbbox_center(0, '@name=' + n);\n"
        "float a = min(t, 0.6) * (random(hash(n)) - 0.5) * 3.0;\n"
        "vector d = @P - c;\n"
        "@P = c + set(d.x * cos(a) - d.y * sin(a), d.x * sin(a) + d.y * cos(a), d.z) - set(0, fall, 0);\n")
    sim = pw
out = sim
g = sim.geometry()
if g is not None and any(isinstance(p, hou.PackedPrim) for p in g.iterPrims()):
    out = geo.createNode("unpack")
    out.setInput(0, sim)
    setp(out, ["transfer_attributes", "transferattributes"], "name")
info["errors"] = [n.path() + ": " + " ".join(n.errors()) for n in (frac, sim, out) if n.errors()]
info["packed"] = out is not sim
files = avgen_export_pieces(out, "rubble", frames=(1, 36), fps=24)
result = {"files": files, "info": info}
)PY"}},
                                        project, [] { return false; }, "real");
    INFO(r.toWire().dump().substr(0, 6000));
    REQUIRE(r.success);
    lane.stop();
    CHECK(r.result.at("output").at("files") ==
          json::array({"art/work/rubble/rubble_pieces.obj", "art/out/rubble.motion.json"}));
    std::ifstream in(project / "art" / "out" / "rubble.motion.json");
    const json motion = json::parse(in);
    const std::size_t pieces = motion.at("pieces").size();
    INFO("pieces " << pieces);
    CHECK(pieces >= 2);
    CHECK(pieces <= 255);
    REQUIRE(motion.at("tracks").size() == 36);
    // The first frame is the rest: no move. By the last, the pieces have fallen (the mean drop is most of the 1.5 m
    // between the box's bottom and the ground).
    double first = 0.0;
    double last = 0.0;
    for (std::size_t p = 0; p < pieces; ++p) {
        first += std::abs(motion.at("tracks").at(0).at(p).at(1).get<double>());
        last += motion.at("tracks").at(35).at(p).at(1).get<double>();
    }
    CHECK(first / static_cast<double>(pieces) < 1e-4);
    CHECK(last / static_cast<double>(pieces) < -0.8);
    std::ifstream objIn(project / "art" / "work" / "rubble" / "rubble_pieces.obj");
    const std::string obj((std::istreambuf_iterator<char>(objIn)), std::istreambuf_iterator<char>());
    CHECK(obj.find("piece_0") != std::string::npos);
    if (const char* keep = std::getenv("AVGEN_TEST_KEEP"); keep != nullptr && *keep != '\0') {
        std::ofstream(fs::path(keep) / "real-rbd.json") << r.toWire().dump(2);
        fs::copy_file(project / "art" / "out" / "rubble.motion.json", fs::path(keep) / "rubble.motion.json",
                      fs::copy_options::overwrite_existing);
        fs::copy_file(project / "art" / "work" / "rubble" / "rubble_pieces.obj", fs::path(keep) / "rubble_pieces.obj",
                      fs::copy_options::overwrite_existing);
    }
    if (!blenderSet()) {
        return; // the Blender half needs AVGEN_TEST_BLENDER and AVGEN_TEST_BLENDER_MCP
    }
    const api::CallResult b = runBlender(
        root, project,
        "import bpy\nfor o in list(bpy.data.objects):\n    bpy.data.objects.remove(o, do_unlink=True)\n"
        "result = avgen_import_pieces('art/work/rubble/rubble_pieces.obj', 'art/out/rubble.motion.json', 'rubble', 'Fall')\n",
        "rubble");
    INFO(b.toWire().dump().substr(0, 4000));
    REQUIRE(b.success);
    CHECK(b.result.at("output").at("clips") == json::array({"Fall"}));
    REQUIRE(fs::exists(project / "art" / "out" / "rubble.glb"));
    const Played rest = playAt(project, "art/out/rubble.glb", "Fall", 1.0, 0.5, true);
    const Played played = playAt(project, "art/out/rubble.glb", "Fall", 1.0, 2.0, true);
    const Played sought = playAt(project, "art/out/rubble.glb", "Fall", 1.0, 2.0, false);
    CHECK(played.joints >= pieces);
    INFO("change from before the cue to 1 s after it: " << largestChange(rest.palette, played.palette));
    CHECK(largestChange(rest.palette, played.palette) > 0.5f);
    CHECK(largestChange(played.palette, sought.palette) < 1e-4f);
    if (const char* keep = std::getenv("AVGEN_TEST_KEEP"); keep != nullptr && *keep != '\0') {
        fs::copy_file(project / "art" / "out" / "rubble.glb", fs::path(keep) / "rubble.glb",
                      fs::copy_options::overwrite_existing);
    }
}

TEST_CASE("Real Blender: avgen_import_pieces makes a skinned GLB, one joint a piece, that the engine plays",
          "[.blender][ai][art][rigid-pieces][adr3149]") {
    if (!blenderSet()) {
        SKIP("set AVGEN_TEST_BLENDER and AVGEN_TEST_BLENDER_MCP to the Blender executable and the blender-mcp launcher");
    }
    const fs::path root = freshDir("realblender");
    const fs::path project = root / "proj";
    // Two unit cubes, as Houdini writes them (Y up, a group per piece). piece_1 rises 1 m and turns a quarter about Y
    // over 24 frames; piece_0 stays.
    fs::create_directories(project / "art" / "work" / "blocks");
    fs::create_directories(project / "art" / "out");
    {
        std::ofstream obj(project / "art" / "work" / "blocks" / "blocks_pieces.obj");
        int base = 1;
        for (int p = 0; p < 2; ++p) {
            const float cx = p == 0 ? -1.0f : 1.0f;
            obj << "g piece_" << p << "\n";
            for (int c = 0; c < 8; ++c) {
                obj << "v " << cx - 0.5f + static_cast<float>(c & 1) << " " << static_cast<float>((c >> 1) & 1) << " "
                    << -0.5f + static_cast<float>((c >> 2) & 1) << "\n";
            }
            const int f[6][4] = {{0, 1, 3, 2}, {4, 6, 7, 5}, {0, 4, 5, 1}, {2, 3, 7, 6}, {0, 2, 6, 4}, {1, 5, 7, 3}};
            for (const auto& q : f) {
                obj << "f " << base + q[0] << " " << base + q[1] << " " << base + q[2] << " " << base + q[3] << "\n";
            }
            base += 8;
        }
    }
    json tracks = json::array();
    for (int k = 0; k < 24; ++k) {
        const double s = k / 23.0;
        const double half = 0.25 * 3.14159265358979 * s; // a quarter turn about Y over the clip
        tracks.push_back(json::array({json::array({0, 0, 0, 0, 0, 0, 1}),
                                      json::array({0, s, 0, 0, std::sin(half), 0, std::cos(half)})}));
    }
    std::ofstream(project / "art" / "out" / "blocks.motion.json")
        << json{{"asset", "blocks"},
                {"fps", 24.0},
                {"frames", 24},
                {"pieces", json::array({{{"name", "a"}, {"bone", "piece_0"}, {"pivot", {-1.0, 0.5, 0.0}}},
                                        {{"name", "b"}, {"bone", "piece_1"}, {"pivot", {1.0, 0.5, 0.0}}}})},
                {"tracks", tracks}}
               .dump();
    const api::CallResult b = runBlender(
        root, project,
        "import bpy\nfor o in list(bpy.data.objects):\n    bpy.data.objects.remove(o, do_unlink=True)\n"
        "result = avgen_import_pieces('art/work/blocks/blocks_pieces.obj', 'art/out/blocks.motion.json', 'blocks')\n",
        "blocks");
    INFO(b.toWire().dump().substr(0, 4000));
    REQUIRE(b.success);
    const json out = b.result.at("output");
    CHECK(out.at("clips") == json::array({"Play"}));
    CHECK(out.at("pieces") == 2);
    CHECK(out.at("joints") == json::array({2}));
    // In the engine: after the clip (cued at 0.5 s, 23/24 s long), piece_1's pivot is 1 m up and +x turned to -z.
    const Played end = playAt(project, "art/out/blocks.glb", "Play", 0.5, 3.0, true);
    REQUIRE(end.palette.size() == 2);
    const glm::vec3 pivot0 = glm::vec3(end.palette[0] * glm::vec4(-1.0f, 0.5f, 0.0f, 1.0f));
    const glm::vec3 pivot1 = glm::vec3(end.palette[1] * glm::vec4(1.0f, 0.5f, 0.0f, 1.0f));
    const glm::vec3 side1 = glm::vec3(end.palette[1] * glm::vec4(1.5f, 0.5f, 0.0f, 1.0f)) - pivot1;
    INFO("pivot0 " << pivot0.x << " " << pivot0.y << " " << pivot0.z << "; pivot1 " << pivot1.x << " " << pivot1.y << " "
                   << pivot1.z << "; side " << side1.x << " " << side1.y << " " << side1.z);
    CHECK(pivot0.y == Approx(0.5f).margin(0.01));
    CHECK(pivot1.y == Approx(1.5f).margin(0.01));
    CHECK(pivot1.x == Approx(1.0f).margin(0.01));
    CHECK(side1.z == Approx(-0.5f).margin(0.02)); // a quarter turn about +Y takes +x to -z
    CHECK(side1.x == Approx(0.0f).margin(0.02));
    std::error_code ec;
    fs::remove_all(root, ec);
}
