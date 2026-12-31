// ADR-2365..2368: Inspect's ImGui-free decisions. The outline tree built client-side from `parent` fields (with the
// lazy pages and the client-side search), the inspector's facts, the asset browser's honest counts, the per-kind asset
// detail with its "not in this build" lines, used-by matching, stems and Go to's rows.

#include "ui/inspect/inspect_logic.hpp"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace avgen::ui::inspect;
using nlohmann::json;

namespace {

json summaryWith(const std::vector<std::pair<std::string, std::string>>& nodes) {
    json list = json::array();
    for (const auto& [name, parent] : nodes) {
        json n{{"name", name}, {"kind", parent.empty() ? "group" : "gltf"}, {"visible", true}};
        if (!parent.empty()) {
            n["parent"] = parent;
        }
        list.push_back(n);
    }
    return json{{"nodes", list}, {"camera", json::object()}, {"bounds", json::object()}, {"counts", json::object()}};
}

std::vector<std::string> names(const OutlineTree& tree, const std::vector<OutlineTree::Row>& rows) {
    std::vector<std::string> out;
    for (const auto& r : rows) {
        out.push_back(r.type == OutlineTree::Row::Type::More ? "+" + std::to_string(r.remaining)
                                                              : tree.node(r.node).name);
    }
    return out;
}

} // namespace

TEST_CASE("The outline is built from the summary's parent fields, collapsed, with orphans and cycles as roots",
          "[ui][inspect][outline]") {
    OutlineTree tree;
    tree.build(parseSummary(summaryWith({{"band", ""},
                                         {"drums", "band"},
                                         {"keys", "band"},
                                         {"sticks", "drums"},
                                         {"lost", "no-such-parent"},
                                         {"x", "y"},
                                         {"y", "x"}}))
                   .nodes);
    REQUIRE(tree.size() == 7);
    OutlineView view;
    // Collapsed by default: the roots only, and the cycle's member that closes the loop is a root.
    const auto top = names(tree, tree.rows(view));
    CHECK(top == std::vector<std::string>{"band", "lost", "x"});
    view.open.insert("band");
    CHECK(names(tree, tree.rows(view)) == std::vector<std::string>{"band", "drums", "keys", "lost", "x"});
    view.open.insert("drums");
    const auto rows = tree.rows(view);
    CHECK(names(tree, rows) == std::vector<std::string>{"band", "drums", "sticks", "keys", "lost", "x"});
    CHECK(rows[2].depth == 2);
    CHECK(tree.breadcrumb(*tree.find("sticks")) == "band > drums");
    view.rootsOpen = false;
    CHECK(tree.rows(view).empty());
}

TEST_CASE("A parent with more than 50 children opens a page at a time, and reveal pages far enough",
          "[ui][inspect][outline]") {
    std::vector<std::pair<std::string, std::string>> nodes{{"crowd", ""}};
    for (int i = 0; i < 130; ++i) {
        nodes.push_back({"member_" + std::to_string(i), "crowd"});
    }
    OutlineTree tree;
    tree.build(parseSummary(summaryWith(nodes)).nodes);
    OutlineView view;
    view.open.insert("crowd");
    auto rows = tree.rows(view);
    REQUIRE(rows.size() == 1 + kLazyChildren + 1); // the parent, a page, and "80 more"
    CHECK(rows.front().childCount == 130);
    CHECK(rows.back().type == OutlineTree::Row::Type::More);
    CHECK(rows.back().remaining == 80);

    OutlineView fresh;
    tree.reveal("member_117", fresh);
    CHECK(fresh.open.contains("crowd"));
    rows = tree.rows(fresh);
    bool shown = false;
    for (const auto& r : rows) {
        shown = shown || (r.type == OutlineTree::Row::Type::Node && tree.node(r.node).name == "member_117");
    }
    CHECK(shown);
}

TEST_CASE("Search and kind chips filter client-side, flat", "[ui][inspect][outline]") {
    json s = summaryWith({{"plaza", ""}, {"Lamp_A", "plaza"}, {"lamp_b", "plaza"}, {"tree", ""}});
    s["nodes"][3]["kind"] = "procedural";
    OutlineTree tree;
    tree.build(parseSummary(s).nodes);
    OutlineView view;
    view.search = "LAMP";
    const auto rows = tree.rows(view);
    CHECK(names(tree, rows) == std::vector<std::string>{"Lamp_A", "lamp_b"});
    CHECK(rows[0].depth == 0);
    view.search.clear();
    view.kinds = {"procedural"};
    CHECK(names(tree, tree.rows(view)) == std::vector<std::string>{"tree"});
    const auto kinds = tree.kindCounts();
    REQUIRE(kinds.size() == 3);
    CHECK(kinds[0] == std::pair<std::string, std::size_t>{"gltf", 2});
}

TEST_CASE("Node facts, driven-by and probe parse read-only from their tools", "[ui][inspect][inspector]") {
    const NodeFacts f = parseNodeFacts(json{{"name", "m1"},
                                            {"kind", "gltf"},
                                            {"parent", "band"},
                                            {"visible", false},
                                            {"position", {1.0, 2.0, 3.5}},
                                            {"scale", {1.0, 1.0, 1.0}},
                                            {"asset", "../models/m.glb"},
                                            {"materialParts", 3},
                                            {"parameters", {"nodes/m1/position", "nodes/m1/scale"}}});
    CHECK(f.parent == "band");
    CHECK_FALSE(f.visible);
    REQUIRE(f.position);
    CHECK(vectorText(*f.position) == "1.00, 2.00, 3.50");
    CHECK_FALSE(f.rotationDegrees);
    CHECK(f.materialParts == std::optional<std::size_t>{3});
    CHECK(f.parameterCount == 2);

    const json routes{{"routes",
                       {{{"source", "audio.bass"}, {"target", "nodes/m1/scale"}, {"op", "add"}, {"amount", 0.5}},
                        {{"source", "audio.high"}, {"target", "nodes/m10/scale"}, {"op", "add"}, {"amount", 1.0}},
                        {{"source", "beat"}, {"target", "camera/fov"}, {"op", "add"}, {"amount", 1.0}}}},
                      {"total", 3}};
    const auto d = drivenBy(routes, "nodes/m1/");
    REQUIRE(d.size() == 1); // "nodes/m10/" is another node
    CHECK(d[0].source == "audio.bass");

    const ProbeFacts p = parseProbe(json{{"camera", json::object()},
                                         {"node",
                                          {{"onScreen", true},
                                           {"rectangleFrom", "geometry"},
                                           {"frame", {{"left", 0.1}, {"right", 0.3}, {"top", 0.2}, {"bottom", 0.6}}},
                                           {"heightFraction", 0.4}}}});
    CHECK(p.known);
    CHECK(p.onScreen);
    CHECK(p.rectangleFrom == "geometry");
    CHECK(p.right > p.left);
}

TEST_CASE("The asset count is honest about the 200 cap and the project scope", "[ui][inspect][assets]") {
    CHECK(assetCountLabel(4, 30, 200) == "4 in this project");
    CHECK(assetCountLabel(200, 200, 200) == "200 in this project (the first 200: refine the search)");
    CHECK(withCommas(1234567) == "1,234,567");
    CHECK(withCommas(999) == "999");
    CHECK(byteSize(12400000) == "11.8 MB");

    const AssetList list = parseAssetList(json{{"assets",
                                                {{{"id", "asset://project/models/a.glb"},
                                                  {"name", "a"},
                                                  {"type", "model"},
                                                  {"source", "project"},
                                                  {"path", "/p/assets/models/a.glb"}},
                                                 {{"id", "/lib/sky.hdr"},
                                                  {"name", "sky"},
                                                  {"type", "environment"},
                                                  {"source", "builtin"},
                                                  {"path", "/lib/sky.hdr"}}}},
                                               {"totalVisible", 2}});
    REQUIRE(list.rows.size() == 2);
    // The asset-root fields (programme 115) are not in this build: absent, never invented.
    CHECK_FALSE(list.rows[0].scope);
    CHECK_FALSE(list.rows[0].bytes);
}

TEST_CASE("Asset detail lines by kind: the import summary, rig joints labelled, and not-in-this-build lines",
          "[ui][inspect][assets]") {
    const AssetDetail model = parseAssetDetail(json{
        {"id", "asset://project/models/rig.glb"},
        {"name", "rig"},
        {"type", "model"},
        {"source", "project"},
        {"path", "/p/assets/models/rig.glb"},
        {"tags", json::array()},
        {"manifest",
         {{"size", 2048},
          {"sha256", "0123456789abcdef0123"},
          {"source", {{"tool", "Blender"}, {"toolVersion", "4.2"}, {"file", "rig.blend"}}},
          {"import",
           {{"triangles", 1200},
            {"meshes", 2},
            {"materials", 1},
            {"materialNames", {"skin"}},
            {"joints", 7},
            {"clipDetail", {{{"name", "walk"}, {"seconds", 1.25}}}},
            {"warnings", {"a warning"}}}}}}});
    const auto lines = assetDetailLines(model);
    const auto has = [&](const std::string& label) {
        for (const auto& l : lines) {
            if (l.label == label) return true;
        }
        return false;
    };
    CHECK(has("rig joints, ancestors included"));
    CHECK(has("triangles"));
    CHECK(has("clip"));
    CHECK(has("authoring file"));
    std::size_t notYet = 0;
    for (const auto& l : lines) {
        notYet += l.notInBuild ? 1 : 0;
    }
    CHECK(notYet == 2); // hierarchy, preview

    const AssetDetail external = parseAssetDetail(json{{"id", "/x/sky.hdr"},
                                                       {"name", "sky"},
                                                       {"type", "environment"},
                                                       {"source", "external"},
                                                       {"path", "/x/sky.hdr"},
                                                       {"tags", json::array()},
                                                       {"manifest", nullptr}});
    CHECK_FALSE(external.hasManifest);
    const auto ext = assetDetailLines(external);
    bool said = false;
    for (const auto& l : ext) {
        said = said || l.value == "external: no import record";
    }
    CHECK(said);
}

TEST_CASE("Used-by matches the scene document's asset paths, relative or absolute, against the asset's",
          "[ui][inspect][assets]") {
    const json doc{{"nodes",
                    {{{"name", "a"}, {"asset", "../meshes/m.glb"}},
                     {{"name", "b"}, {"asset", "/proj/meshes/m.glb"}},
                     {{"name", "c"}, {"asset", "../meshes/other.glb"}},
                     {{"name", "g"}, {"kind", "group"}},
                     {{"name", "d"}, {"asset", "./../meshes/m.glb"}}}}};
    const auto users = usedBy(doc, "/proj/meshes/m.glb", "/proj/scene", &lexicallyNormal);
    CHECK(users == std::vector<std::string>{"a", "b", "d"});
    CHECK(usedBy(doc, "", "/proj/scene", &lexicallyNormal).empty());
}

TEST_CASE("Stems and their live levels parse from their tools", "[ui][inspect][stems]") {
    const auto stems = parseStems(json{{"roles", json::array()},
                                       {"stems",
                                        {{{"key", "bass"},
                                          {"label", "Bass"},
                                          {"role", "bass"},
                                          {"path", "/a/bass.wav"},
                                          {"offsetSeconds", 0.0},
                                          {"gainDb", -3.0},
                                          {"signalCount", 12},
                                          {"analysis",
                                           {{"analysed", true},
                                            {"channels", 2},
                                            {"durationSeconds", 60.0},
                                            {"sampleRate", 48000},
                                            {"peak", 0.9},
                                            {"silent", false},
                                            {"diagnostics", {{{"severity", "warning"}, {"message", "clipped"}}}}}}}}}});
    REQUIRE(stems.size() == 1);
    CHECK(stems[0].gainDb == -3.0);
    CHECK(stems[0].diagnostics == std::vector<std::string>{"warning: clipped"});
    const auto levels = stemLevels(json{{"signals",
                                         {{{"name", "stem.bass.onset"}, {"isEvent", true}, {"value", 1.0}},
                                          {{"name", "stem.bass.rms"}, {"isEvent", false}, {"value", 0.2}},
                                          {{"name", "stem.bass.level"}, {"isEvent", false}, {"value", 0.7}},
                                          {{"name", "stem.pad.rms"}, {"isEvent", false}, {"value", 0.1}}}}});
    CHECK(levels.at("bass") == 0.2); // the absolute loudness, not the level measured against its own loudness
    CHECK(levels.at("pad") == 0.1);
    CHECK(levels.size() == 2);       // an onset or a band is not a level
}

TEST_CASE("Stem meters are truthful: nothing when stopped or silent, something when loud, and they settle",
          "[ui][inspect][stems][meters]") {
    CHECK(meterFromRms(0.0, 0.0) == 0.0);
    CHECK(meterFromRms(0.0004, 0.0) < 0.05);          // a silent passage reads near empty
    CHECK(meterFromRms(0.3, 0.0) > 0.5);              // a loud one reads well above it
    CHECK(meterFromRms(0.3, -12.0) < meterFromRms(0.3, 0.0)); // post-gain
    // Stopped: whatever was shown decays to exactly 0 and stays there.
    double shown = 0.8;
    for (int i = 0; i < 200; ++i) {
        shown = advanceMeter(shown, meterFromRms(0.5, 0.0), 1.0 / 60.0, false);
    }
    CHECK(shown == 0.0);
    for (int i = 0; i < 30; ++i) {
        shown = advanceMeter(shown, 0.9, 1.0 / 60.0, false);
        CHECK(shown == 0.0);
    }
    // Playing a loud section: above 0; a silent one: back to near 0.
    for (int i = 0; i < 6; ++i) { // a quick rise, not a jump (ADR-3445)
        shown = advanceMeter(shown, meterFromRms(0.3, 0.0), 1.0 / 60.0, true);
    }
    CHECK(shown > 0.5);
    for (int i = 0; i < 200; ++i) {
        shown = advanceMeter(shown, meterFromRms(0.0, 0.0), 1.0 / 60.0, true);
    }
    CHECK(shown < 0.01);
}

TEST_CASE("Go to's @ and # rows come from find_nodes and asset.search", "[ui][inspect][goto]") {
    const auto nodes = foundNodes(json{{"nodes", {{{"name", "m1"}, {"kind", "gltf"}, {"parent", "band"}}}},
                                       {"matched", 1}});
    REQUIRE(nodes.size() == 1);
    CHECK(nodes[0].id == "m1");
    CHECK(nodes[0].detail.find("band") != std::string::npos);
    const auto assets = foundAssets(json{{"assets",
                                          {{{"id", "asset://project/models/a.glb"},
                                            {"name", "a"},
                                            {"type", "model"},
                                            {"source", "project"},
                                            {"path", "/p/a.glb"}}}}});
    REQUIRE(assets.size() == 1);
    CHECK(assets[0].id == "asset://project/models/a.glb");
    CHECK(assets[0].label == "a");
}

TEST_CASE("With a search the count names matches, not the catalogue; a refused asset.get keeps what is known",
          "[ui][inspect][assets]") {
    CHECK(assetCountLabel(3, 3, 200, true) == "3 match");
    CHECK(assetCountLabel(200, 200, 200, true) == "200 match (the first 200: refine the search)");

    AssetList list = parseAssetList(json{{"assets",
                                          {{{"id", "/lib/models/m.glb"},
                                            {"name", "m"},
                                            {"type", "model"},
                                            {"source", "builtin"},
                                            {"path", "/lib/models/m.glb"}}}},
                                         {"totalVisible", 1}});
    const AssetDetail d = assetDetailWithout("/lib/models/m.glb", &list, "not inside a folder this session may read");
    CHECK(d.type == "model");
    CHECK(d.source == "builtin");
    CHECK_FALSE(d.hasManifest);
    bool refused = false;
    bool claimedExternal = false;
    for (const DetailLine& l : assetDetailLines(d)) {
        refused = refused || (l.label == "asset.get" && l.value.find("not inside") != std::string::npos);
        claimedExternal = claimedExternal || l.value == "external: no import record";
    }
    CHECK(refused);
    CHECK_FALSE(claimedExternal); // it cannot know that, and does not say it
    const AssetDetail bare = assetDetailWithout("/x/y.glb", nullptr, "");
    CHECK(bare.name == "y");
    CHECK(bare.type.empty());
}

TEST_CASE("The Assets tab lists the files in the project's references folder", "[unit][ui][inspect][references]") {
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / "avgen-test-references";
    fs::remove_all(root);
    CHECK(listReferences(root, 100).empty()); // no folder at all
    fs::create_directories(root / "references" / "sub");
    const auto put = [&](const fs::path& rel, const std::string& text) {
        std::ofstream(root / "references" / rel) << text;
    };
    put("mood board.png", "12345");
    put("notes.txt", "hello");
    put("sub/Sketch.PDF", "x");
    put(".hidden", "x");

    const std::vector<AssetRow> rows = listReferences(root, 100);
    REQUIRE(rows.size() == 3);
    CHECK(rows[0].name == "mood board.png");
    CHECK(rows[1].name == "notes.txt");
    CHECK(rows[2].name == "sub/Sketch.PDF");
    CHECK(rows[0].type == "reference");
    CHECK(rows[0].bytes == 5);
    CHECK(rows[0].path == (root / "references" / "mood board.png").string());
    CHECK(listReferences(root, 2).size() == 2);

    CHECK(filterReferences(rows, "").size() == 3);
    const auto found = filterReferences(rows, "SKETCH");
    REQUIRE(found.size() == 1);
    CHECK(found[0].name == "sub/Sketch.PDF");
    fs::remove_all(root);
}
