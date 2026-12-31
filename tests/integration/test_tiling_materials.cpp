// ADR-3368: repeating materials made in Blender. The prelude's `avgen_tile` helpers and the tiling-materials skill.
//
//   - always: the prelude carries the helpers; the skill is the art agent's when Blender can run, and every call it shows
//     has the helper's own signature, so the text and the Python cannot drift apart;
//   - with Blender installed: a small tile through the real art lane (Studio's sandbox, a real headless Blender, the
//     stand-in bridge): the same files twice, maps `material.set_textures` takes as they are, and a check that finds each
//     thing it says it finds;
//   - hidden `[.blender]`: the skill's worked example, word for word, through the same lane at its full size.

#include "ai/agent_roles.hpp"
#include "ai/art_lane.hpp"
#include "ai/art_sandbox.hpp"
#include "ai/art_tiles.hpp"
#include "ai/studio_plugin.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "support/gltf_fixture.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <sstream>
#include <string>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

std::string slurp(const fs::path& p) {
    std::ifstream in(p);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::string skill(const std::string& name) {
    return slurp(fs::path(AVGEN_SOURCE_DIR) / "resources" / "studio-plugin" / "skills" / name / "SKILL.md");
}

// The skill's example, as an agent would paste it.
std::string workedExample() {
    const std::string text = skill("tiling-materials");
    const std::size_t from = text.find("```python\n");
    REQUIRE(from != std::string::npos);
    return text.substr(from + 10, text.find("```", from + 10) - from - 10);
}

// `name(...)` definitions in the helpers, without `self`.
std::map<std::string, std::string> definitions() {
    std::map<std::string, std::string> out;
    const std::string& code = ai::tileBlenderHelpers();
    const std::regex def(R"(def ([a-z_]+)\((?:self(?:, )?)?([^\n]*)\):\n)");
    for (auto it = std::sregex_iterator(code.begin(), code.end(), def); it != std::sregex_iterator(); ++it) {
        out[(*it)[1].str()] = (*it)[2].str();
    }
    return out;
}

constexpr const char* kBlender = "/Applications/Blender.app/Contents/MacOS/Blender";

struct Lane {
    fs::path root;
    fs::path project;
    ai::ArtLane lane;

    explicit Lane(const std::string& name) {
        root = fs::temp_directory_path() / ("avgen_tiles_" + name + "_" + std::to_string(::getpid()));
        std::error_code ec;
        fs::remove_all(root, ec);
        fs::create_directories(root / "proj", ec);
        root = fs::weakly_canonical(root, ec);
        project = root / "proj";
        const char* h = std::getenv("HOME");
        ai::ArtLaneConfig c;
        c.blender = kBlender;
        c.blenderMcp = AVGEN_FAKE_BLENDER_MCP; // only blender.run is used, and Studio runs that itself
        c.home = h != nullptr ? fs::weakly_canonical(fs::path(h)) : fs::path{};
        c.tempParent = root;
        lane.configure(c);
        lane.setProject(project);
        INFO(lane.status().reason);
        REQUIRE(lane.status().available);
    }
    ~Lane() {
        lane.stop();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    json run(const std::string& code) {
        const api::CallResult r = lane.call("blender.run", json{{"code", code}}, [] { return false; });
        INFO(r.toWire().dump().substr(0, 3000));
        REQUIRE(r.success);
        return r.result;
    }
};

std::map<std::string, std::string> hashesOf(const json& result, const std::string& folder) {
    std::map<std::string, std::string> out;
    for (const json& f : result.at("produced")) {
        const std::string path = f.at("path");
        if (path.rfind(folder, 0) == 0) {
            out[path] = f.at("sha256");
        }
    }
    return out;
}

constexpr const char* kSmallTile = R"PY(
t = avgen_tile("test_brick", size=256, metres=1.0, seed=5)
t.bake(t.blocks(6, 3, gap=0.02, thick=0.02, shift=0.5, vary=0.006, tilt=0.002, lift=0.002))
n = t.noise(5, 1)
marks = t.scratches(30, 0.2, 0.004, seed=2)
face = t.step(t.height, 0.004, 0.012)
colour = t.mix("#9a9080", t.ramp(n, (0.3, "#7a3f2c"), (0.7, "#a86648")), face)
result = t.save(colour, 0.9 - 0.2 * face * n, 0.0, t.height + 0.0005 * n - 0.0004 * marks)
)PY";

} // namespace

TEST_CASE("The Blender prelude defines the repeating-material helpers before the agent's script", "[ai][art][tile-material]") {
    const std::string prelude = ai::artPrelude("/p/art");
    const auto script = prelude.find("# ---- the art agent's script ----");
    for (const char* def : {"\ndef avgen_tile(name, size=1024, metres=1.0, seed=1):", "\ndef avgen_tile_check(",
                            "\ndef avgen_tile_material(", "\ndef avgen_tile_uv("}) {
        INFO(def);
        REQUIRE(prelude.find(def) != std::string::npos);
        CHECK(prelude.find(def) < script);
    }
    const std::string& helpers = ai::tileBlenderHelpers();
    CHECK(helpers.back() == '\n');
    // Bounded: the largest tile is 2048, a bake uses at most four threads and a fixed number of samples on the CPU.
    CHECK(helpers.find("_AVGEN_TILE_SIZES = (256, 512, 1024, 2048)") != std::string::npos);
    CHECK(helpers.find("min(4, _avgen_os.cpu_count() or 1)") != std::string::npos);
    CHECK(helpers.find("sc.cycles.device = \"CYCLES\", \"CPU\"") != std::string::npos);
    CHECK(helpers.find("use_adaptive_sampling, sc.cycles.seed = 16, False") != std::string::npos);
    for (const char* never : {"/Users/", "import subprocess", "import urllib", "import socket"}) {
        CHECK(helpers.find(never) == std::string::npos);
    }
}

TEST_CASE("The tiling-materials skill comes with Blender, and shows the helpers as they are", "[ai][art][skills][tile-material]") {
    const std::string name = "avgen-studio:tiling-materials";
    const auto has = [&](const std::vector<std::string>& skills) {
        return std::find(skills.begin(), skills.end(), name) != skills.end();
    };
    CHECK(has(ai::studioSkillsFor("art", ai::ArtApps::blenderOnly(true))));
    CHECK_FALSE(has(ai::studioSkillsFor("art", ai::ArtApps{})));
    CHECK_FALSE(has(ai::studioSkillsFor("engine", ai::ArtApps::blenderOnly(true))));
    const std::string role = ai::agentRoles(ai::ArtApps::blenderOnly(true), {}, true)[1].prompt;
    CHECK(role.find("tiling-materials") != std::string::npos);
    CHECK(skill("art-apps").find("tiling-materials") != std::string::npos);

    const std::string text = skill("tiling-materials");
    const std::map<std::string, std::string> defs = definitions();
    REQUIRE(defs.count("blocks") == 1);
    // Every call the skill shows in its text is one the helpers define; one shown with its defaults has the same ones.
    const std::regex call(R"(`(?:t\.|t = )?([a-z_]+)\(([^`]*)\)`)");
    int whole = 0;
    for (auto it = std::sregex_iterator(text.begin(), text.end(), call); it != std::sregex_iterator(); ++it) {
        const std::string fn = (*it)[1].str();
        const std::string args = (*it)[2].str();
        INFO((*it)[0].str());
        REQUIRE(defs.count(fn) == 1);
        if (args.find("=None") != std::string::npos || args.find("seed=") != std::string::npos) {
            CHECK(defs.at(fn) == args);
            ++whole;
        }
    }
    CHECK(whole >= 7); // avgen_tile, noise, scratches, blocks, bake, save, avgen_tile_check
    const std::string example = workedExample();
    const std::regex use(R"(\bt\.([a-z_]+)\()");
    for (auto it = std::sregex_iterator(example.begin(), example.end(), use); it != std::sregex_iterator(); ++it) {
        INFO((*it)[1].str());
        CHECK(defs.count((*it)[1].str()) == 1);
    }
    // The map names and conventions are the ones the other skills and the engine use.
    for (const char* said : {"material.set_textures", "normalConvention", "heightDepth", "tileMetres", "uvScale", "Designer"}) {
        INFO(said);
        CHECK(text.find(said) != std::string::npos);
    }
}

TEST_CASE("A repeating material through the art lane: the same files twice, and maps material.set_textures takes as they are",
          "[ai][art][tile-material][blender-real]") {
    if (!fs::exists(kBlender) || !ai::artSandboxSupported()) {
        SKIP("Blender or the sandbox is not here");
    }
    Lane rig("maps");
    const json first = rig.run(kSmallTile);
    const json report = first.at("output");
    INFO(report.dump(1));
    CHECK(report.at("ok") == true);
    CHECK(report.at("problems").empty());
    CHECK(report.at("normalConvention") == "opengl");
    CHECK(report.at("heightDepth").get<double>() > 0.015);
    CHECK(report.at("heightDepth").get<double>() < 0.025);
    // The script is the material's source, and the picture is where Create looks for it.
    CHECK(slurp(rig.project / "art" / "src" / "blender" / "test_brick.py") == kSmallTile);
    CHECK(fs::is_regular_file(rig.project / "art" / "preview" / "test_brick_tile.png"));
    const auto one = hashesOf(first, "art/materials/test_brick/");
    REQUIRE(one.size() == 5); // four maps and the hand-off

    // The same script again writes the same bytes: nothing under the folder changed, so nothing is listed as produced.
    fs::rename(rig.project / "art" / "materials" / "test_brick", rig.project / "kept");
    const json second = rig.run(kSmallTile);
    CHECK(hashesOf(second, "art/materials/test_brick/") == one);

    // The engine takes the four files as they are.
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    api::SessionOptions o;
    o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
    o.permissions.writeRoots = {rig.root};
    auto made = api::Session::create(std::move(o), host);
    REQUIRE(made.has_value());
    const std::unique_ptr<api::Session> s = std::move(*made);
    const auto ok = [&](const std::string& tool, const json& args) {
        const api::CallResult r = s->call(tool, args);
        INFO(tool << ": " << r.toWire().dump().substr(0, 1500));
        REQUIRE(r.success);
        return r.result;
    };
    s->pump();
    const fs::path folder = ok("project.create", json{{"path", "wall/"}, {"scene", "empty"}}).at("folder").get<std::string>();
    std::vector<testsupport::GlbMesh> meshes(1);
    meshes[0].node = "slab";
    meshes[0].material = "Wall";
    testsupport::appendPlane(meshes[0], {-1.0f, -1.0f}, {1.0f, 1.0f}, 0.0f);
    meshes[0].baseColorTexture.width = 2; // so the file carries UVs
    meshes[0].baseColorTexture.height = 2;
    meshes[0].baseColorTexture.rgba = std::vector<std::uint8_t>(16, 200);
    fs::create_directories(folder / "assets" / "models");
    fs::copy_file(testsupport::writeMeshesGlb("tiles_wall", meshes), folder / "assets" / "models" / "slab.glb",
                  fs::copy_options::overwrite_existing);
    ok("scene.create_node", json{{"name", "slab"}, {"asset", "asset://project/models/slab.glb"}});
    json maps = json::object();
    for (const auto& [slot, file] : report.at("files").items()) {
        const fs::path to = folder / file.get<std::string>();
        fs::create_directories(to.parent_path());
        fs::copy_file(rig.project / file.get<std::string>(), to, fs::copy_options::overwrite_existing);
        maps[slot] = file;
    }
    const json set = ok("material.set_textures", json{{"node", "slab"}, {"material", "Wall"}, {"maps", maps},
                                                      {"normalConvention", report.at("normalConvention")}, {"uvScale", 2.0},
                                                      {"heightDepth", report.at("heightDepth")}});
    CHECK(set.at("textures").size() == 4);
    CHECK(set.value("warnings", json::array()).empty());
}

TEST_CASE("The tile check names edges that do not meet, a wrong size, a normal map saved as colour and an empty map",
          "[ai][art][tile-material][blender-real]") {
    if (!fs::exists(kBlender) || !ai::artSandboxSupported()) {
        SKIP("Blender or the sandbox is not here");
    }
    Lane rig("check");
    const json said = rig.run(R"PY(
import numpy as np
n, rng, out = 256, np.random.RandomState(1), {}
def good(name, size=n):
    t = avgen_tile(name, size=size, metres=1.0, seed=5)
    t.save(t.ramp(t.noise(5, 1), (0.3, "#775544"), (0.7, "#aa9988")), t.noise(6, 2), 0.0, height=t.noise(8, 3) * 0.004)
    return avgen_tile_check(name)["problems"]
def spoil(slot, a):
    good("spoilt")
    _avgen_png(_avgen_os.path.join(AVGEN_ART, "materials", "spoilt", "spoilt_%s.png" % slot), a)
    return avgen_tile_check("spoilt")["problems"]
grain = rng.rand(n, n)
out["good"] = good("good") + good("good_large", 1024)
out["shift"] = spoil("baseColor", np.dstack([0.4 + np.linspace(0, 0.25, n)[None, :] + 0.3 * grain] * 3))
cut = 0.5 + 0.02 * grain
cut[100:140, -30:] = 0.9
out["cut"] = spoil("height", cut)
line = 0.5 + 0.02 * grain
line[:1], line[-1:] = 0.1, 0.1
out["joint on the edge"] = spoil("height", line)
out["small"] = spoil("orm", rng.rand(128, 128, 3))
out["asked"] = avgen_tile_check("good", 1024)["problems"]
out["washed"] = spoil("normal", np.dstack([0.735 + 0.02 * grain, 0.735 + 0.02 * grain, np.ones((n, n))]))
out["empty"] = spoil("baseColor", np.full((n, n, 3), 0.4))
good("spoilt")
_avgen_os.remove(_avgen_os.path.join(AVGEN_ART, "materials", "spoilt", "spoilt_orm.png"))
out["missing"] = avgen_tile_check("spoilt")["problems"]
refused = []
for bad in (lambda: avgen_tile("a", size=4096), lambda: avgen_tile("a/b"), lambda: avgen_tile("a").noise(2.5),
            lambda: avgen_tile("a").blocks(5, 3, gap=0.01, thick=0.01, shift=0.5)):
    try:
        bad()
        refused.append("")
    except ValueError as e:
        refused.append(str(e))
out["refused"] = refused
result = out
)PY").at("output");
    INFO(said.dump(1));
    CHECK(said.at("good").empty());
    CHECK(said.at("joint on the edge").empty());
    const auto finds = [&](const char* which, const char* words) {
        INFO(which);
        REQUIRE(said.at(which).size() >= 1);
        CHECK(said.at(which)[0].get<std::string>().find(words) != std::string::npos);
    };
    finds("shift", "left and right edges do not meet");
    finds("cut", "left and right edges do not meet");
    finds("small", "differ in size");
    finds("asked", "it should be 1024 x 1024");
    finds("washed", "saved as sRGB");
    finds("empty", "baseColor is empty");
    finds("missing", "no orm map");
    for (const json& r : said.at("refused")) {
        CHECK_FALSE(r.get<std::string>().empty());
    }
}

TEST_CASE("The skill's worked example runs as it is written inside the lane's time", "[.blender][ai][art][tile-material]") {
    if (!fs::exists(kBlender) || !ai::artSandboxSupported()) {
        SKIP("Blender or the sandbox is not here");
    }
    Lane rig("example");
    const json r = rig.run(workedExample());
    INFO(r.at("output").dump(1));
    CHECK(r.at("output").at("problems").empty());
    CHECK(r.at("output").at("notes").empty());
    CHECK(r.at("output").at("size") == 1024);
    CHECK(r.at("seconds").get<double>() < 300.0);
}
