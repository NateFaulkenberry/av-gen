// ADR-2520: the acceptance demos' bookkeeping (app/demo_run.hpp), the two arms' names, and the fakes the demos run
// against: the scripts parse, and the fake blender-mcp's `glb` and `png` ops write files the engine's loaders accept.
// The demos themselves are windowed Studio runs (tools/demo/run-demo.sh, inside a GPU-lock hold).

#include "app/demo_run.hpp"
#include "assets/image.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

using avgen::app::DemoPhase;
using avgen::app::DemoRun;
using avgen::app::DemoVerdict;
namespace fs = std::filesystem;

namespace {

struct Lines {
    std::vector<std::string> all;
    std::vector<std::string> bad;
};

DemoRun makeRun(Lines& lines) {
    DemoRun r("c2demo", fs::temp_directory_path() / "avgen-demo-run-test");
    r.sink = [&lines](bool ok, const std::string& line) {
        lines.all.push_back(line);
        if (!ok) {
            lines.bad.push_back(line);
        }
    };
    return r;
}

} // namespace

TEST_CASE("DemoRun: each step is recorded once, logged as it lands, and summarised in declaration order", "[demo-driver]") {
    Lines lines;
    DemoRun r = makeRun(lines);
    r.declare("1", "prompt");
    r.declare("2", "delegation");
    r.declare("3", "decision");
    r.addPhase(DemoPhase{"only", 10.0, {"1", "2", "3"}, false, "", false, nullptr, [&r] {
                             r.pass("2", "two rows");
                             r.pass("1", "sent");
                             r.skip("3", "nobody asked");
                             return true;
                         }});
    CHECK_FALSE(r.tick(0.0));
    CHECK(r.tick(0.1));
    CHECK(r.finished());
    CHECK(r.failures() == 0);
    REQUIRE(lines.all.size() >= 4);
    CHECK(lines.all[1] == "ui-script c2demo: step 2 delegation: PASS two rows");
    CHECK(lines.all[3] == "ui-script c2demo: step 3 decision: SKIP nobody asked");
    CHECK_FALSE(r.fail("1", "late")); // a second verdict is not recorded
    CHECK(r.verdict("1") == DemoVerdict::Pass);
    const std::vector<std::string> sum = r.summary();
    REQUIRE(sum.size() == 4);
    CHECK(sum[0].find("| 1 ") != std::string::npos); // declaration order, not recording order
    CHECK(sum.back() == "ui-script c2demo: summary: 2 PASS, 1 SKIP, 0 FAIL, 0 NOT RUN");
}

TEST_CASE("DemoRun: a timed-out phase fails its open steps, or skips them when the phase says so", "[demo-driver]") {
    Lines lines;
    DemoRun r = makeRun(lines);
    r.declare("6", "decision");
    r.declare("7", "show");
    r.declare("8", "undo");
    r.addPhase(DemoPhase{"model-dependent", 5.0, {"6"}, true, "the model asked nothing", false, nullptr, [] { return false; }});
    r.addPhase(DemoPhase{"broken", 5.0, {"7"}, false, "no hold", false, nullptr, [] { return false; }});
    r.addPhase(DemoPhase{"fine", 5.0, {"8"}, false, "", false, nullptr, [&r] { return r.pass("8", "ok"); }});
    double t = 0.0;
    while (!r.tick(t) && t < 60.0) {
        t += 1.0;
    }
    REQUIRE(r.finished());
    CHECK(r.verdict("6") == DemoVerdict::Skip);
    CHECK(r.verdict("7") == DemoVerdict::Fail);
    CHECK(r.verdict("8") == DemoVerdict::Pass); // a failed phase does not stop the run
    CHECK(r.failures() == 1);
    CHECK(r.steps()[0].detail.find("the model asked nothing") != std::string::npos);
}

TEST_CASE("DemoRun: a required phase's timeout stops the run, and what never ran counts as a failure", "[demo-driver]") {
    Lines lines;
    DemoRun r = makeRun(lines);
    r.declare("1", "settle");
    r.declare("2", "later");
    bool laterRan = false;
    r.addPhase(DemoPhase{"settle", 2.0, {"1"}, false, "Studio never settled", true, nullptr, [] { return false; }});
    r.addPhase(DemoPhase{"later", 2.0, {"2"}, false, "", false, nullptr, [&laterRan] {
                             laterRan = true;
                             return true;
                         }});
    double t = 0.0;
    while (!r.tick(t) && t < 30.0) {
        t += 1.0;
    }
    REQUIRE(r.finished());
    CHECK_FALSE(laterRan);
    CHECK(r.verdict("1") == DemoVerdict::Fail);
    CHECK(r.verdict("2") == DemoVerdict::NotRun);
    CHECK(r.failures() == 2);
    CHECK(r.summary().back() == "ui-script c2demo: summary: 0 PASS, 0 SKIP, 1 FAIL, 1 NOT RUN");
}

TEST_CASE("DemoRun: the run waits for its captures before it says it is finished", "[demo-driver]") {
    Lines lines;
    DemoRun r = makeRun(lines);
    r.declare("1", "one");
    r.addPhase(DemoPhase{"one", 5.0, {"1"}, false, "", false, nullptr, [&r] {
                             r.capture("01-one.png");
                             return r.pass("1", "ok");
                         }});
    CHECK_FALSE(r.tick(0.0));
    CHECK_FALSE(r.tick(0.1)); // a capture is still queued
    const auto shot = r.takeCapture();
    REQUIRE(shot);
    CHECK(shot->filename() == "01-one.png");
    CHECK(shot->parent_path() == r.outDir());
    CHECK(r.tick(0.2));
}

TEST_CASE("demoClip keeps a verdict's detail on one line", "[demo-driver]") {
    CHECK(avgen::app::demoClip("a\nb\tc", 10) == "a b c");
    CHECK(avgen::app::demoClip(std::string(20, 'x'), 5) == "xxxxx...");
}

TEST_CASE("The demos' fake scripts parse and name only tools a role may call", "[demo-driver]") {
    for (const char* name : {"c2-demo.ai-script.json", "journey.ai-script.json"}) {
        CAPTURE(name);
        std::ifstream in(fs::path(AVGEN_SOURCE_DIR) / "tests" / "data" / "studio" / name);
        REQUIRE(in);
        const nlohmann::json doc = nlohmann::json::parse(in, nullptr, false);
        REQUIRE(doc.is_object());
        REQUIRE(doc.contains("turns"));
        std::set<std::string> agents;
        for (const nlohmann::json& turn : doc["turns"]) {
            for (const nlohmann::json& g : turn.value("delegations", nlohmann::json::array())) {
                const std::string agent = g.value("agent", "");
                agents.insert(agent);
                for (const nlohmann::json& c : g.value("toolCalls", nlohmann::json::array())) {
                    const std::string tool = c.value("name", "");
                    if (tool.rfind("blender.", 0) == 0) {
                        CHECK(agent == "art"); // the Blender lane is the art agent's alone
                    }
                    if (agent == "art") { // the art agent writes only by importing (agent_roles.hpp)
                        CHECK((tool == "asset.import" || tool.rfind("blender.", 0) == 0 || tool == "scene.get_summary" ||
                               tool == "parameter.get"));
                    }
                }
            }
        }
        CHECK(agents.contains("art"));
        CHECK(agents.contains("engine"));
    }
}

#ifdef AVGEN_FAKE_BLENDER_MCP
TEST_CASE("The fake blender-mcp's glb and png ops write a GLB and a PNG that load", "[demo-driver]") {
    const fs::path dir = fs::temp_directory_path() / ("avgen-demo-fake-blender-" + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    // One MCP session over a pipe: initialize, then one execute_blender_code_for_cli whose prelude names the art folder
    // and whose script uses relative paths, as the demo's does.
    const std::string code = "# ---- AV Gen Studio's art lane prelude ----\nAVGEN_ART = \"" + dir.string() +
                             "\"\n# ---- the art agent's script ----\nglb out/obelisk.glb 0.1 0.1 0.1 0 0.9 1\npng preview/obelisk.png 40 44 50\n";
    const nlohmann::json call{{"jsonrpc", "2.0"},
                              {"id", 2},
                              {"method", "tools/call"},
                              {"params", {{"name", "execute_blender_code_for_cli"}, {"arguments", {{"code", code}}}}}};
    const fs::path input = dir / "in.jsonl";
    {
        std::ofstream o(input);
        o << R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})" << "\n" << call.dump() << "\n";
    }
    const std::string command = std::string("'") + AVGEN_FAKE_BLENDER_MCP + "' < '" + input.string() + "' > '" +
                                (dir / "out.jsonl").string() + "'";
    REQUIRE(std::system(command.c_str()) == 0);
    std::ifstream out(dir / "out.jsonl");
    std::string line;
    nlohmann::json answer;
    while (std::getline(out, line)) {
        const nlohmann::json j = nlohmann::json::parse(line, nullptr, false);
        if (j.is_object() && j.value("id", 0) == 2) {
            answer = j;
        }
    }
    REQUIRE(answer.is_object());
    CHECK_FALSE(answer["result"].value("isError", true));
    // The GLB: a binary glTF 2.0 header, a JSON chunk naming one mesh with POSITION, NORMAL and indices.
    {
        std::ifstream g(dir / "out" / "obelisk.glb", std::ios::binary);
        REQUIRE(g);
        std::string bytes((std::istreambuf_iterator<char>(g)), std::istreambuf_iterator<char>());
        REQUIRE(bytes.size() > 20);
        CHECK(bytes.substr(0, 4) == "glTF");
        std::uint32_t jsonLength = 0;
        std::memcpy(&jsonLength, bytes.data() + 12, 4);
        const nlohmann::json gltf = nlohmann::json::parse(bytes.substr(20, jsonLength), nullptr, false);
        REQUIRE(gltf.is_object());
        CHECK(gltf["meshes"].size() == 1);
        CHECK(gltf["accessors"][0]["count"] == 24);
        CHECK(gltf["nodes"][0]["name"] == "obelisk");
    }
    // The PNG: the engine's own decoder reads it at its size.
    {
        auto facts = avgen::assets::probeImage(dir / "preview" / "obelisk.png");
        REQUIRE(facts);
        CHECK(facts->width == 96);
        CHECK(facts->height == 160);
        auto image = avgen::assets::loadImage(dir / "preview" / "obelisk.png", true);
        CHECK(image.has_value());
    }
    fs::remove_all(dir);
}
#endif
