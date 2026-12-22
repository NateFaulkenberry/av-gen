// Reading, searching and editing a Substance 3D Designer graph (.sbs XML) without Designer: the XML reader and writer, the
// node catalogue read from Designer's own folders, the inspector's compact map and its size cap, the checks a compiler does
// not make (a connection to nothing, an input a node does not have, a value where an image is wanted, a loop, a setting
// that is not there, a value of the wrong type), and the edits with what each refuses. Everything here runs on small
// graphs written in this file and a stand-in for Designer's folders; no Designer process.

#include "ai/designer_graph.hpp"

#include "integration/designer_graph_fixtures.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

struct World {
    fs::path dir;
    std::unique_ptr<ai::DesignerCatalogue> cat;
    World() {
        dir = fs::temp_directory_path() / ("avgen_designer_graph_" + std::to_string(::getpid()));
        std::error_code ec;
        fs::remove_all(dir, ec);
        designer_fixtures::writeResources(dir);
        cat = std::make_unique<ai::DesignerCatalogue>(dir);
    }
    ~World() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

std::unique_ptr<ai::SbsXml> parse(const std::string& xml) {
    auto r = ai::parseSbsXml(xml);
    REQUIRE(r);
    return std::move(*r);
}

std::string replaceOnce(std::string text, const std::string& from, const std::string& to) {
    const std::size_t at = text.find(from);
    REQUIRE(at != std::string::npos);
    text.replace(at, from.size(), to);
    return text;
}

bool anyProblem(const std::vector<ai::SbsProblem>& ps, const std::string& severity, const std::string& needle) {
    for (const ai::SbsProblem& p : ps) {
        if (p.severity == severity && p.message.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool anyProblem(const std::vector<ai::SbsProblem>& ps, const std::string& needle) { return anyProblem(ps, "error", needle); }

std::string errors(const std::vector<ai::SbsProblem>& ps) {
    std::string s;
    for (const ai::SbsProblem& p : ps) {
        s += p.severity + ": " + p.where + ": " + p.message + "\n";
    }
    return s;
}

json op(std::initializer_list<std::pair<std::string, json>> kv) {
    json j = json::object();
    for (const auto& [k, v] : kv) {
        j[k] = v;
    }
    return j;
}

} // namespace

TEST_CASE("The XML reader and writer: a round trip keeps every value, and what is not well-formed is refused with its place",
          "[ai][designer][graph]") {
    const std::string xml = designer_fixtures::editGraph();
    auto a = parse(xml);
    const std::string written = ai::writeSbsXml(*a);
    auto b = parse(written);
    CHECK(ai::writeSbsXml(*b) == written);
    // The same elements and values come back, whatever the layout.
    CHECK(b->name == "package");
    CHECK(b->childV("identifier") == "tint");
    REQUIRE(b->child("content") != nullptr);
    CHECK(b->child("content")->child("graph")->child("compNodes")->children("compNode").size() == 5);
    // A node is one line, so a person reading the file or a diff sees one node per line.
    CHECK(written.find("<compNode><uid v=\"1200\"/>") != std::string::npos);

    auto text = ai::parseSbsXml("<a v=\"x &amp; &lt;y&gt; &#65; &#10;\"/>");
    REQUIRE(text);
    CHECK((*text)->v() == "x & <y> A \n");
    CHECK(ai::writeSbsXml(**text).find("&amp; &lt;y&gt; A &#10;") != std::string::npos);

    const auto bad = [](const std::string& s) {
        auto r = ai::parseSbsXml(s);
        REQUIRE_FALSE(r);
        return r.error().message;
    };
    CHECK(bad("<a><b></a>").find("closes") != std::string::npos);
    CHECK(bad("<!DOCTYPE a [<!ENTITY x \"y\">]><a/>").find("DOCTYPE") != std::string::npos);
    CHECK(bad("<a>\n<b v=\"1\"\n</a>").find("line 3") != std::string::npos);
    CHECK(bad("<a/><b/>").find("second root") != std::string::npos);
    CHECK(bad("<a v=\"&nope;\"/>").find("entity") != std::string::npos);
    CHECK(bad("<a v=1/>").find("quotes") != std::string::npos);
    CHECK(bad("").find("no root") != std::string::npos);
}

TEST_CASE("The node catalogue is read from Designer's own folders: atomic nodes from the reference, library graphs from the "
          "packages",
          "[ai][designer][graph]") {
    World w;
    REQUIRE(w.cat->ensureLoaded());
    // Four atomic nodes (the graph's own output bridge is not one a graph holds as a filter), two library graphs.
    CHECK(w.cat->atomicCount() == 4);
    CHECK(w.cat->libraryCount() == 4);
    const ai::SbsNodeDef* blend = w.cat->atomic("blend");
    REQUIRE(blend != nullptr);
    CHECK(blend->label == "Blend");
    REQUIRE(blend->inputs.size() == 3);
    CHECK(blend->inputs[0].id == "source");
    CHECK(blend->input("destination") != nullptr);
    CHECK(blend->outputs.size() == 1);
    const ai::SbsSetting* mode = blend->setting("blendingmode");
    REQUIRE(mode != nullptr);
    CHECK(mode->type == "INTEGER1");
    CHECK(mode->def == "0");
    REQUIRE(mode->values.size() == 3);
    CHECK(mode->values[1].value == 1);
    CHECK(mode->values[1].name == "Add (linear dodge)");
    CHECK(blend->setting("opacitymult")->type == "FLOAT1");
    CHECK(blend->setting("outputsize")->type == "INTEGER2"); // `$outputsize` is written without the `$` in a graph
    CHECK(w.cat->atomic("uniform")->setting("colorswitch")->type == "BOOLEAN");
    CHECK(w.cat->atomic("uniform")->setting("outputcolor")->type == "FLOAT4");
    CHECK(w.cat->atomic("uniform")->setting("outputcolor")->def == "0 0 0 1");
    // A node that needs a function graph says so, and the editor will not add it.
    CHECK_FALSE(w.cat->atomic("pixelprocessor")->note.empty());
    CHECK(w.cat->atomic("nope") == nullptr);

    const ai::SbsNodeDef* clouds = w.cat->library("noise_clouds_2", "clouds_2");
    REQUIRE(clouds != nullptr);
    CHECK(clouds->inputs.empty());
    REQUIRE(clouds->outputs.size() == 1);
    CHECK(clouds->outputs[0].id == "output");
    CHECK(clouds->setting("scale")->type == "INTEGER1");
    CHECK(clouds->setting("scale")->min == "1");
    CHECK(clouds->setting("scale")->max == "12");
    const ai::SbsNodeDef* scan = w.cat->libraryByName("histogram_scan").at(0);
    REQUIRE(scan->inputs.size() == 1);
    CHECK(scan->inputs[0].id == "Input_1");
    CHECK(scan->inputs[0].usage == "grayscale");

    // Search by words: the name beats the description; a kind narrows; nothing found is an empty list, not an error.
    auto hit = w.cat->search("blend", "", 10);
    REQUIRE(hit);
    CHECK(hit->at("results")[0].at("name") == "blend");
    CHECK(hit->at("results")[0].at("kind") == "atomic");
    auto cloud = w.cat->search("pattern puffs", "library", 10);
    REQUIRE(cloud);
    REQUIRE(cloud->at("results").size() == 1);
    CHECK(cloud->at("results")[0].at("package") == "noise_clouds_2");
    CHECK(w.cat->search("zzzz", "", 10)->at("total") == 0);
    CHECK_FALSE(w.cat->search("x", "bogus", 10));
    auto all = w.cat->search("", "atomic", 2);
    CHECK(all->at("total") == 4);
    CHECK(all->at("shown") == 2);
    // One node in full: every setting with type and choices.
    auto full = w.cat->detail("blend", "");
    REQUIRE(full);
    CHECK(full->at("settings").size() == 3);
    CHECK(full->at("inputs")[0].at("label") == "Foreground");
    CHECK(full->dump().find("Add (linear dodge)") != std::string::npos);
    CHECK_FALSE(w.cat->detail("nope", ""));
    CHECK_FALSE(w.cat->detail("clouds_2", "wrong_package"));
    // Nothing a person reads carries a development wording.
    CHECK(full->dump().find("SDValue") == std::string::npos);
}

TEST_CASE("designer inspect: a graph as a compact map with its connections, exposed settings and outputs", "[ai][designer][graph]") {
    World w;
    auto doc = parse(designer_fixtures::editGraph());
    auto map = ai::inspectSbs(*doc, {}, w.cat.get());
    REQUIRE(map);
    CHECK(map->at("package").at("identifier") == "tint");
    REQUIRE(map->at("graphs").size() == 1);
    const json& g = map->at("graphs")[0];
    CHECK(g.at("id") == "tint");
    REQUIRE(g.at("settings").size() == 1);
    CHECK(g.at("settings")[0].at("id") == "color");
    CHECK(g.at("settings")[0].at("type") == "FLOAT4");
    CHECK(g.at("settings")[0].at("default") == "0.6 0.3 0.2 1");
    REQUIRE(g.at("outputs").size() == 2);
    CHECK(g.at("outputs")[0].at("id") == "basecolor");
    CHECK(g.at("outputs")[0].at("usage") == "baseColor");
    CHECK(g.at("outputs")[0].at("from") == "1200");
    REQUIRE(g.at("nodes").size() == 5);
    const json& n0 = g.at("nodes")[0];
    CHECK(n0.at("id") == "1200");
    CHECK(n0.at("type") == "uniform");
    CHECK(n0.at("out") == "1201");
    CHECK(n0.at("params").at("outputcolor") == "=color"); // follows the exposed setting
    const json& blend = g.at("nodes")[3];
    CHECK(blend.at("type") == "blend");
    CHECK(blend.at("in").at("source") == "1200"); // a single-output source needs no output id
    CHECK(blend.at("in").at("destination") == "1400");
    CHECK(blend.at("params").at("blendingmode") == 0);
    CHECK(g.at("nodes")[1].at("type") == "output");
    CHECK(g.at("nodes")[1].at("output") == "basecolor");
    CHECK(map->at("problems").empty());
    // A graph that is not there says which are.
    ai::SbsInspectOptions o;
    o.graph = "nope";
    auto r = ai::inspectSbs(*doc, o, w.cat.get());
    REQUIRE_FALSE(r);
    CHECK(r.error().message.find("tint") != std::string::npos);
}

TEST_CASE("designer inspect holds its answer to a size and continues from an offset", "[ai][designer][graph]") {
    World w;
    // A graph of 300 chained blur-free levels nodes.
    auto doc = parse(designer_fixtures::editGraph());
    ai::SbsXml* nodes = doc->child("content")->child("graph")->child("compNodes");
    std::string prev = "1200";
    std::string prevOut = "1201";
    for (int i = 0; i < 300; ++i) {
        ai::SbsXml& n = nodes->add("compNode");
        const std::string uid = std::to_string(2000 + i * 2);
        n.addV("uid", uid);
        ai::SbsXml& c = n.add("connections").add("connection");
        c.addV("identifier", "input1");
        c.addV("connRef", prev);
        c.addV("connRefOutput", prevOut);
        n.add("compOutputs").add("compOutput").addV("uid", std::to_string(2001 + i * 2));
        n.child("compOutputs")->child("compOutput")->addV("comptype", "1");
        n.add("compImplementation").add("compFilter").addV("filter", "levels");
        prev = uid;
        prevOut = std::to_string(2001 + i * 2);
    }
    ai::SbsInspectOptions o;
    o.maxBytes = 6000;
    auto first = ai::inspectSbs(*doc, o, w.cat.get());
    REQUIRE(first);
    const json& g = first->at("graphs")[0];
    CHECK(g.at("nodeCount") == 305);
    CHECK(g.at("truncated") == true);
    CHECK(first->dump().size() < 9000);
    const std::size_t shown = g.at("nodes").size();
    CHECK(shown > 5);
    CHECK(shown < 305);
    CHECK(g.at("nextNodeOffset") == shown);
    o.nodeOffset = shown;
    auto next = ai::inspectSbs(*doc, o, w.cat.get());
    REQUIRE(next);
    CHECK(next->at("graphs")[0].at("nodes")[0].at("id") != g.at("nodes")[0].at("id"));
}

TEST_CASE("The checks a compiler does not make: each refusal names the node and says what is wrong", "[ai][designer][graph]") {
    World w;
    const std::string good = designer_fixtures::editGraph();
    {
        auto doc = parse(good);
        INFO(errors(ai::checkSbs(*doc, w.cat.get())));
        CHECK(ai::checkSbs(*doc, w.cat.get()).empty());
    }
    SECTION("a connection to a node that is not there (a dangling reference)") {
        auto doc = parse(replaceOnce(good, "<connRef v=\"1200\"/><connRefOutput v=\"1201\"/></connection></connections><GUILayout>"
                                           "<gpos v=\"176 0 0\"/>",
                                     "<connRef v=\"4242\"/><connRefOutput v=\"1201\"/></connection></connections><GUILayout>"
                                     "<gpos v=\"176 0 0\"/>"));
        const auto ps = ai::checkSbs(*doc, w.cat.get());
        CHECK(anyProblem(ps, "node 4242, which is not in the graph"));
    }
    SECTION("an output the source node does not have") {
        auto doc = parse(replaceOnce(good, "<connRefOutput v=\"1201\"/></connection></connections><GUILayout><gpos v=\"176 0 0\"/>",
                                     "<connRefOutput v=\"9999\"/></connection></connections><GUILayout><gpos v=\"176 0 0\"/>"));
        CHECK(anyProblem(ai::checkSbs(*doc, w.cat.get()), "has no such output"));
    }
    SECTION("an input the node does not have") {
        auto doc = parse(replaceOnce(good, "<identifier v=\"source\"/>", "<identifier v=\"sauce\"/>"));
        const auto ps = ai::checkSbs(*doc, w.cat.get());
        CHECK(anyProblem(ps, "has no input 'sauce'"));
        CHECK(anyProblem(ps, "source")); // and names the ones it has
    }
    SECTION("a value where an image is wanted (a connection of the wrong type)") {
        // node 1200 now makes a value (comptype 256): an image input must refuse it
        auto doc = parse(replaceOnce(good, "<compOutput><uid v=\"1201\"/><comptype v=\"1\"/>", "<compOutput><uid v=\"1201\"/><comptype v=\"256\"/>"));
        CHECK(anyProblem(ai::checkSbs(*doc, w.cat.get()), "wants an image but node 1200 makes a value"));
    }
    SECTION("a loop") {
        // the blend reads itself through the first uniform node's (now connected) input: 1200 <- 1500 <- 1200
        auto doc = parse(replaceOnce(good, "<compNode><uid v=\"1200\"/><GUILayout>",
                                     "<compNode><uid v=\"1200\"/><connections><connection><identifier v=\"source\"/><connRef v=\"1500\"/>"
                                     "<connRefOutput v=\"1501\"/></connection></connections><GUILayout>"));
        const auto ps = ai::checkSbs(*doc, w.cat.get());
        CHECK(anyProblem(ps, "loop"));
    }
    SECTION("a setting the node does not have, and its valid names") {
        auto doc = parse(replaceOnce(good, "<name v=\"blendingmode\"/>", "<name v=\"blendmode\"/>"));
        const auto ps = ai::checkSbs(*doc, w.cat.get());
        CHECK(anyProblem(ps, "has no setting 'blendmode'"));
        CHECK(anyProblem(ps, "blendingmode"));
    }
    SECTION("a value of the wrong type") {
        auto doc = parse(replaceOnce(good, "<constantValueFloat4 v=\"0.5 0.5 0.5 1\"/>", "<constantValueFloat1 v=\"0.5\"/>"));
        CHECK(anyProblem(ai::checkSbs(*doc, w.cat.get()), "is FLOAT4 but was given a FLOAT1 value"));
        auto doc2 = parse(replaceOnce(good, "<constantValueFloat4 v=\"0.5 0.5 0.5 1\"/>", "<constantValueFloat4 v=\"0.5 0.5 0.5\"/>"));
        CHECK(anyProblem(ai::checkSbs(*doc2, w.cat.get()), "4 number(s)"));
    }
    SECTION("a node reading an exposed setting that the graph does not have") {
        auto doc = parse(replaceOnce(good, "<constantValueString v=\"color\"/>", "<constantValueString v=\"colour\"/>"));
        CHECK(anyProblem(ai::checkSbs(*doc, w.cat.get()), "reads the setting 'colour', which the graph does not have"));
    }
    SECTION("a node type Designer does not have; two nodes with one id") {
        auto doc = parse(replaceOnce(good, "<filter v=\"blend\"/>", "<filter v=\"blendy\"/>"));
        CHECK(anyProblem(ai::checkSbs(*doc, w.cat.get()), "'blendy' is not a node type Designer has"));
        auto dup = parse(replaceOnce(good, "<compNode><uid v=\"1400\"/>", "<compNode><uid v=\"1200\"/>"));
        CHECK(anyProblem(ai::checkSbs(*dup, w.cat.get()), "two nodes have the id 1200"));
    }
    SECTION("an output with no node feeding it is a warning, not an error") {
        auto doc = parse(replaceOnce(good, "<connections><connection><identifier v=\"inputNodeOutput\"/><connRef v=\"1500\"/>"
                                           "<connRefOutput v=\"1501\"/></connection></connections>",
                                     ""));
        const auto ps = ai::checkSbs(*doc, w.cat.get());
        CHECK(anyProblem(ps, "warning", "not connected to anything"));
        CHECK_FALSE(anyProblem(ps, "error", "connected"));
    }
    SECTION("without a catalogue the checks that need a definition are skipped, the structural ones are not") {
        auto doc = parse(replaceOnce(good, "<filter v=\"blend\"/>", "<filter v=\"blendy\"/>"));
        CHECK(ai::checkSbs(*doc, nullptr).empty());
        auto lost = parse(replaceOnce(good, "<connRef v=\"1500\"/>", "<connRef v=\"4242\"/>"));
        CHECK(anyProblem(ai::checkSbs(*lost, nullptr), "not in the graph"));
    }
}

TEST_CASE("Edits: a setting, a node, a connection, an exposed input and output, each checked and each leaving a valid graph",
          "[ai][designer][graph]") {
    World w;
    auto doc = parse(designer_fixtures::editGraph());
    const json edits = json::array({
        op({{"op", "set_param"}, {"node", "1400"}, {"name", "outputcolor"}, {"value", json::array({0.1, 0.2, 0.3, 1})}}),
        op({{"op", "set_param"}, {"node", "1500"}, {"name", "blendingmode"}, {"value", 3}}),
        op({{"op", "add_node"}, {"type", "levels"}, {"as", "lv"}, {"params", json{{"levelinlow", json::array({0.2, 0.2, 0.2, 0})}}},
            {"inputs", json{{"input1", "1500"}}}}),
        op({{"op", "add_node"}, {"library", "clouds_2"}, {"as", "cl"}, {"params", json{{"scale", 5}}}}),
        op({{"op", "add_node"}, {"library", "histogram_scan"}, {"as", "scan"}, {"inputs", json{{"Input_1", "cl"}}},
            {"params", json{{"Position", 0.25}}}}),
        op({{"op", "expose_input"}, {"id", "coverage"}, {"type", "float"}, {"default", 0.4}, {"min", 0}, {"max", 1}}),
        op({{"op", "bind_param"}, {"node", "scan"}, {"name", "Position"}, {"setting", "coverage"}}),
        op({{"op", "connect"}, {"node", "1500"}, {"input", "opacity"}, {"from", "scan.Output"}}),
        op({{"op", "expose_input"}, {"id", "photo"}, {"type", "image_color"}, {"as", "photo"}}),
        op({{"op", "expose_output"}, {"id", "leveled"}, {"from", "lv"}, {"usage", "roughness"}}),
        op({{"op", "set_default"}, {"setting", "color"}, {"value", json::array({1, 0, 0, 1})}}),
    });
    auto r = ai::editSbs(*doc, "", edits, w.cat.get());
    REQUIRE(r);
    INFO(r->report.dump(1));
    CHECK(r->introduced.empty());
    CHECK(r->report.at("applied").size() == edits.size());
    // the written document reads back and checks clean
    auto back = parse(r->xml);
    INFO(errors(ai::checkSbs(*back, w.cat.get())));
    CHECK(ai::checkSbs(*back, w.cat.get()).empty());
    auto map = ai::inspectSbs(*back, {}, w.cat.get());
    REQUIRE(map);
    const json& g = map->at("graphs")[0];
    CHECK(g.at("nodeCount") == 5 + 3 + 1 + 1);
    // the setting, the library nodes with their dependencies, the exposed input node and the output
    CHECK(map->at("dependencies").size() == 2);
    bool sawBlend = false;
    bool sawLevels = false;
    bool sawScan = false;
    for (const json& n : g.at("nodes")) {
        if (n.at("id") == "1500") {
            sawBlend = true;
            CHECK(n.at("params").at("blendingmode") == 3);
            CHECK(n.at("in").contains("opacity"));
        }
        if (n.at("type") == "levels") {
            sawLevels = true;
            CHECK(n.at("in").at("input1") == "1500");
            CHECK(n.at("params").at("levelinlow") == json::array({0.2, 0.2, 0.2, 0}));
        }
        if (n.at("type") == "histogram_scan") {
            sawScan = true;
            CHECK(n.at("params").at("Position") == "=coverage");
            CHECK(n.at("from") == "sbs://histogram_scan.sbs");
        }
    }
    CHECK(sawBlend);
    CHECK(sawLevels);
    CHECK(sawScan);
    bool coverage = false;
    for (const json& s : g.at("settings")) {
        if (s.at("id") == "coverage") {
            coverage = true;
            CHECK(s.at("type") == "FLOAT1");
            CHECK(s.at("default") == "0.4");
            CHECK(s.at("max") == "1");
        }
        if (s.at("id") == "color") {
            CHECK(s.at("default") == "1 0 0 1");
        }
    }
    CHECK(coverage);
    REQUIRE(g.at("imageInputs").size() == 1);
    CHECK(g.at("imageInputs")[0].at("id") == "photo");
    CHECK(g.at("imageInputs")[0].contains("node"));
    CHECK(g.at("outputs").size() == 3);
    CHECK(g.at("outputs")[2].at("id") == "leveled");
    CHECK(g.at("outputs")[2].at("usage") == "roughness");
    // the created ids are reported by their names
    bool named = false;
    for (const json& c : r->report.at("created")) {
        named = named || c.value("as", "") == "lv";
    }
    CHECK(named);
}

TEST_CASE("Edits that cannot be applied are refused with the reason and leave nothing to write", "[ai][designer][graph]") {
    World w;
    const auto run = [&](const json& edits, const std::string& graph = {}) {
        auto doc = parse(designer_fixtures::editGraph());
        return ai::editSbs(*doc, graph, edits, w.cat.get());
    };
    const auto refusal = [&](const json& edit) {
        auto r = run(json::array({edit}));
        REQUIRE_FALSE(r);
        return r.error().message;
    };
    // bad arguments and unknown names
    CHECK(refusal(op({{"op", "bogus"}})).find("unknown edit 'bogus'") != std::string::npos);
    CHECK(refusal(op({{"op", "set_param"}, {"node", "9"}, {"name", "x"}, {"value", 1}})).find("no node '9'") != std::string::npos);
    const std::string spelled = refusal(op({{"op", "set_param"}, {"node", "1500"}, {"name", "blendmode"}, {"value", 1}}));
    CHECK(spelled.find("no setting 'blendmode'") != std::string::npos);
    CHECK(spelled.find("blendingmode") != std::string::npos); // the valid names
    CHECK(refusal(op({{"op", "set_param"}, {"node", "1500"}, {"name", "blendingmode"}, {"value", "multiply"}}))
              .find("INTEGER1") != std::string::npos);
    CHECK(refusal(op({{"op", "set_param"}, {"node", "1500"}, {"name", "blendingmode"}, {"value", 1.5}})).find("whole numbers") !=
          std::string::npos);
    CHECK(refusal(op({{"op", "set_param"}, {"node", "1400"}, {"name", "outputcolor"}, {"value", json::array({1, 2})}}))
              .find("4 number(s)") != std::string::npos);
    CHECK(refusal(op({{"op", "set_param"}, {"node", "1300"}, {"name", "x"}, {"value", 1}})).find("no settings") != std::string::npos);
    CHECK(refusal(op({{"op", "set_param"}, {"node", "1500"}, {"name", "blendingmode"}, {"value", 1}, {"stray", true}}))
              .find("takes no 'stray'") != std::string::npos);
    // nodes that cannot be added
    CHECK(refusal(op({{"op", "add_node"}, {"type", "nope"}})).find("not an atomic node") != std::string::npos);
    CHECK(refusal(op({{"op", "add_node"}, {"type", "pixelprocessor"}})).find("function graph") != std::string::npos);
    CHECK(refusal(op({{"op", "add_node"}, {"library", "no_such_graph"}})).find("no library graph") != std::string::npos);
    CHECK(refusal(op({{"op", "add_node"}, {"type", "blend"}, {"library", "clouds_2"}})).find("one of them") != std::string::npos);
    // connections
    const std::string noInput = refusal(op({{"op", "connect"}, {"node", "1500"}, {"input", "backdrop"}, {"from", "1400"}}));
    CHECK(noInput.find("has no input 'backdrop'") != std::string::npos);
    CHECK(noInput.find("destination") != std::string::npos);
    CHECK(refusal(op({{"op", "connect"}, {"node", "1500"}, {"input", "opacity"}, {"from", "7777"}})).find("no node '7777'") !=
          std::string::npos);
    CHECK(refusal(op({{"op", "connect"}, {"node", "1500"}, {"input", "opacity"}, {"from", "1200.5"}})).find("no output '5'") !=
          std::string::npos);
    CHECK(refusal(op({{"op", "connect"}, {"node", "1500"}, {"input", "opacity"}, {"from", "1300"}})).find("output node") !=
          std::string::npos);
    CHECK(refusal(op({{"op", "connect"}, {"node", "1500"}, {"input", "opacitymult"}, {"from", "1400"}})).find("is a setting") !=
          std::string::npos);
    CHECK(refusal(op({{"op", "connect"}, {"node", "1500"}, {"input", "opacity"}, {"from", "1500"}})).find("its own output") !=
          std::string::npos);
    CHECK(refusal(op({{"op", "disconnect"}, {"node", "1500"}, {"input", "opacity"}})).find("is not connected") != std::string::npos);
    // removing a node that is still read; the graph's own output nodes
    const std::string still = refusal(op({{"op", "remove_node"}, {"node", "1200"}}));
    CHECK(still.find("still reads node 1200") != std::string::npos);
    CHECK(refusal(op({{"op", "remove_node"}, {"node", "1300"}})).find("output node") != std::string::npos);
    // exposing
    CHECK(refusal(op({{"op", "expose_input"}, {"id", "color"}, {"type", "float"}})).find("already has an input") != std::string::npos);
    CHECK(refusal(op({{"op", "expose_input"}, {"id", "x"}, {"type", "vec9"}})).find("float, float2") != std::string::npos);
    CHECK(refusal(op({{"op", "expose_input"}, {"id", "x"}, {"type", "float"}, {"default", "high"}})).find("FLOAT1") != std::string::npos);
    CHECK(refusal(op({{"op", "expose_output"}, {"id", "basecolor"}, {"from", "1400"}})).find("already has an output") !=
          std::string::npos);
    CHECK(refusal(op({{"op", "bind_param"}, {"node", "1400"}, {"name", "outputcolor"}, {"setting", "nope"}})).find("no exposed setting") !=
          std::string::npos);
    CHECK(refusal(op({{"op", "set_default"}, {"setting", "nope"}, {"value", 1}})).find("no exposed setting") != std::string::npos);
    // a call with no edits, a graph that does not exist
    CHECK_FALSE(run(json::array()));
    CHECK_FALSE(run(json::array({op({{"op", "remove_node"}, {"node", "1400"}})}), "other"));
    // the first edit that fails stops the call and names its number
    auto r = run(json::array({op({{"op", "set_param"}, {"node", "1400"}, {"name", "outputcolor"}, {"value", json::array({0, 0, 0, 1})}}),
                              op({{"op", "remove_node"}, {"node", "1200"}})}));
    REQUIRE_FALSE(r);
    CHECK(r.error().message.find("edit 2 (remove_node) was not applied") != std::string::npos);
}

TEST_CASE("An edit that would leave the graph with a problem is reported as one the edit introduced", "[ai][designer][graph]") {
    World w;
    auto doc = parse(designer_fixtures::editGraph());
    // 1200 reads the blend that reads 1200: a loop, made by one connect
    auto r = ai::editSbs(*doc, "", json::array({op({{"op", "connect"}, {"node", "1200"}, {"input", "x"}, {"from", "1500"}})}), w.cat.get());
    // 'x' is not an input of uniform: refused at the edit
    CHECK_FALSE(r);
    auto doc2 = parse(designer_fixtures::editGraph());
    auto loop = ai::editSbs(*doc2, "",
                            json::array({op({{"op", "add_node"}, {"type", "levels"}, {"as", "a"}, {"inputs", json{{"input1", "1500"}}}}),
                                         op({{"op", "connect"}, {"node", "1500"}, {"input", "opacity"}, {"from", "a"}})}),
                            w.cat.get());
    REQUIRE(loop);
    REQUIRE_FALSE(loop->introduced.empty());
    CHECK(anyProblem(loop->introduced, "loop"));
    // a graph that already had a problem does not blame the edit for it
    auto doc3 = parse(replaceOnce(designer_fixtures::editGraph(), "<filter v=\"blend\"/>", "<filter v=\"blendy\"/>"));
    auto fine = ai::editSbs(*doc3, "", json::array({op({{"op", "set_param"}, {"node", "1400"}, {"name", "outputcolor"}, {"value", json::array({0, 0, 0, 1})}})}),
                            w.cat.get());
    REQUIRE(fine);
    CHECK(fine->introduced.empty());
    CHECK(fine->report.at("problems").dump().find("blendy") != std::string::npos); // still listed, as it was
}

TEST_CASE("A new graph starts empty and is built by edits alone: a mask blends two images", "[ai][designer][graph]") {
    World w;
    auto doc = parse(ai::newSbsPackage("blended"));
    CHECK(ai::checkSbs(*doc, w.cat.get()).empty());
    const json edits = json::array({
        op({{"op", "expose_input"}, {"id", "under"}, {"type", "image_color"}, {"as", "under"}}),
        op({{"op", "expose_input"}, {"id", "over"}, {"type", "image_color"}, {"as", "over"}}),
        op({{"op", "expose_input"}, {"id", "coverage"}, {"type", "float"}, {"default", 0.5}}),
        op({{"op", "add_node"}, {"library", "clouds_2"}, {"as", "noise"}}),
        op({{"op", "add_node"}, {"library", "histogram_scan"}, {"as", "mask"}, {"inputs", json{{"Input_1", "noise"}}}}),
        op({{"op", "bind_param"}, {"node", "mask"}, {"name", "Position"}, {"setting", "coverage"}}),
        op({{"op", "add_node"}, {"type", "blend"}, {"as", "mix"},
            {"inputs", json{{"source", "over"}, {"destination", "under"}, {"opacity", "mask"}}}}),
        op({{"op", "expose_output"}, {"id", "basecolor"}, {"from", "mix"}, {"usage", "baseColor"}}),
    });
    auto r = ai::editSbs(*doc, "", edits, w.cat.get());
    REQUIRE(r);
    INFO(r->report.dump(1));
    CHECK(r->introduced.empty());
    auto back = parse(r->xml);
    CHECK(ai::checkSbs(*back, w.cat.get()).empty());
    auto map = ai::inspectSbs(*back, {}, w.cat.get());
    const json& g = map->at("graphs")[0];
    CHECK(g.at("imageInputs").size() == 2);
    CHECK(g.at("outputs")[0].at("usage") == "baseColor");
    // the blend's colour output comes from the colour inputs
    for (const json& n : g.at("nodes")) {
        if (n.at("type") == "blend") {
            CHECK(n.at("in").size() == 3);
        }
    }
}

TEST_CASE("remove_node, disconnect and rewiring leave the graph consistent", "[ai][designer][graph]") {
    World w;
    auto doc = parse(designer_fixtures::editGraph());
    auto r = ai::editSbs(*doc, "",
                         json::array({op({{"op", "disconnect"}, {"node", "1500"}, {"input", "source"}}),
                                      op({{"op", "connect"}, {"node", "1500"}, {"input", "destination"}, {"from", "1200"}}),
                                      op({{"op", "remove_node"}, {"node", "1400"}})}),
                         w.cat.get());
    REQUIRE(r);
    CHECK(r->introduced.empty());
    auto back = parse(r->xml);
    CHECK(ai::checkSbs(*back, w.cat.get()).empty());
    auto map = ai::inspectSbs(*back, {}, w.cat.get());
    const json& g = map->at("graphs")[0];
    CHECK(g.at("nodeCount") == 4);
    for (const json& n : g.at("nodes")) {
        if (n.at("id") == "1500") {
            CHECK_FALSE(n.at("in").contains("source"));
            CHECK(n.at("in").at("destination") == "1200");
        }
    }
}

TEST_CASE("Common settings, a main output among several, and removing an exposed output", "[ai][designer][graph]") {
    World w;
    const auto edit = [&](const json& edits) { return ai::editSbs(*parse(designer_fixtures::editGraph()), "", edits, w.cat.get()); };
    SECTION("a node takes Designer's common settings, atomic or library, written as Designer writes them") {
        auto r = edit(json::array({
            op({{"op", "set_param"}, {"node", "1500"}, {"name", "randomseed"}, {"value", 7}}),
            op({{"op", "set_param"}, {"node", "1500"}, {"name", "outputsize"}, {"value", json::array({9, 9})}}),
            op({{"op", "add_node"}, {"library", "clouds_2"}, {"as", "cl"},
                {"params", json{{"randomseed", 5}, {"tiling", 3}, {"pixelsize", json::array({1, 1})}}}}),
            op({{"op", "expose_input"}, {"id", "seed"}, {"type", "int"}, {"default", 3}}),
            op({{"op", "bind_param"}, {"node", "cl"}, {"name", "randomseed"}, {"setting", "seed"}}),
        }));
        REQUIRE(r);
        CHECK(r->introduced.empty());
        CHECK(r->xml.find("<name v=\"randomseed\"/>") != std::string::npos);
        CHECK(r->xml.find("<constantValueInt2 v=\"9 9\"/>") != std::string::npos);
        CHECK(r->xml.find("<constantValueFloat2 v=\"1 1\"/>") != std::string::npos);
        CHECK(ai::checkSbs(*parse(r->xml), w.cat.get()).empty());
        // a wrong type is still refused
        auto bad = edit(json::array({op({{"op", "set_param"}, {"node", "1500"}, {"name", "randomseed"}, {"value", "x"}})}));
        REQUIRE_FALSE(bad);
        CHECK(bad.error().message.find("INTEGER1") != std::string::npos);
    }
    SECTION("a node with several outputs is read from its output named output, unless that is ambiguous") {
        auto r = edit(json::array({op({{"op", "add_node"}, {"library", "twin"}, {"as", "t"}}),
                                   op({{"op", "connect"}, {"node", "1500"}, {"input", "opacity"}, {"from", "t"}})}));
        REQUIRE(r);
        auto amb = edit(json::array({op({{"op", "add_node"}, {"library", "pair"}, {"as", "p"}}),
                                     op({{"op", "connect"}, {"node", "1500"}, {"input", "opacity"}, {"from", "p"}})}));
        REQUIRE_FALSE(amb);
        CHECK(amb.error().message.find("write it as node.output") != std::string::npos);
    }
    SECTION("remove_output takes the exposed output and its output node together") {
        auto r = edit(json::array({op({{"op", "remove_output"}, {"id", "mixed"}})}));
        REQUIRE(r);
        CHECK(r->introduced.empty());
        auto back = parse(r->xml);
        CHECK(ai::checkSbs(*back, w.cat.get()).empty());
        auto map = ai::inspectSbs(*back, {}, w.cat.get());
        REQUIRE(map);
        const json& g = map->at("graphs")[0];
        CHECK(g.at("outputs").size() == 1);
        CHECK(g.at("nodeCount") == 4);
        CHECK(r->xml.find("v=\"1101\"") == std::string::npos);
        // replace: remove and expose again
        auto again = edit(json::array({op({{"op", "remove_output"}, {"id", "mixed"}}),
                                       op({{"op", "expose_output"}, {"id", "mixed"}, {"from", "1400"}})}));
        REQUIRE(again);
        auto gone = edit(json::array({op({{"op", "remove_output"}, {"id", "nope"}})}));
        REQUIRE_FALSE(gone);
        CHECK(gone.error().message.find("no output 'nope'") != std::string::npos);
    }
}
