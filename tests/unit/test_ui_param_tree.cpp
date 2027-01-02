// ADR-3443: every value of the project as one tree: the names, the order, what is open and what a search finds.

#include "ui/edit/param_tree.hpp"

#include <catch2/catch_test_macros.hpp>

#include <set>

namespace ed = avgen::ui::edit;

namespace {

std::vector<ed::ParamEntry> entries() {
    return {{"nodes/Fern 10/position", "position"},
            {"nodes/Fern 2/wind/strength", "wind strength"},
            {"nodes/Fern 2/wind/enabled", "wind enabled"},
            {"nodes/Fern 2/wind/response", "wind response"},
            {"nodes/Fern 2/position", "position"},
            {"post/bloom/threshold", "bloom threshold"},
            {"post/bloom/intensity", "Bloom intensity"},
            {"post/bloom/enabled", "bloom"},
            {"post/grade/contrast", "contrast"},
            {"post/grade/saturation", "saturation"},
            {"post/exposure", "exposure"},
            {"camera/fov", "Field of view"},
            {"camera/lens/focalLength", "focal length"},
            {"camera/lens/aperture", "aperture"},
            {"zebra/stripes", "stripes"},
            {"env/journey/distance", "journey distance"},
            {"env/fog/density", "fog density"},
            {"env/fog/height", "fog height"}};
}

// "Post-processing >" for an open heading, "+" for a closed one, a row by its label, two spaces a level.
std::vector<std::string> text(const ed::TreeLines& lines) {
    std::vector<std::string> out;
    for (const ed::TreeLine& l : lines.lines) {
        out.push_back(std::string(static_cast<std::size_t>(l.depth) * 2, ' ') +
                      (l.kind == ed::TreeLine::Kind::Value ? l.row.label
                                                           : (l.open ? "- " : "+ ") + l.title + " " + std::to_string(l.count)));
    }
    return out;
}

ed::TreeLines open(const ed::ParamTree& tree, std::set<std::string> keys, const std::string& search = {}) {
    ed::TreeLinesOptions o;
    o.search = search;
    if (search.empty()) {
        o.isOpen = [keys](const std::string& key, bool) { return keys.contains(key); };
    }
    return ed::treeLines(tree, o);
}

} // namespace

TEST_CASE("The tree's first level has names and an order a person works in", "[ui][edit][param-tree][adr3443]") {
    const ed::ParamTree tree = ed::ParamTree::build(entries());
    CHECK(text(open(tree, {})) == std::vector<std::string>{"+ Main camera 3", "+ Post-processing 6", "+ Environment 3", "+ Objects 5", "+ Zebra 1"});
    CHECK(tree.has("post/bloom/enabled"));
    CHECK_FALSE(tree.has("post/bloom"));
}

TEST_CASE("Groups open inside groups, and a row never says what its headings say", "[ui][edit][param-tree][adr3443]") {
    const ed::ParamTree tree = ed::ParamTree::build(entries());
    const ed::TreeLines lines = open(tree, {"post", "post/bloom", "env"});
    CHECK(text(lines) == std::vector<std::string>{"+ Main camera 3", "- Post-processing 6", "  Exposure", "  - Bloom 3", "    Intensity",
                                                  "    Threshold", "  + Grade 2", "- Environment 3", "  Journey distance", "  + Fog 2",
                                                  "+ Objects 5", "+ Zebra 1"});
    // The switch is in the heading, and what it switches knows it.
    CHECK(lines.lines[3].gate == "post/bloom/enabled");
    CHECK(lines.lines[4].gatedBy == "post/bloom/enabled");
    CHECK(lines.lines[4].row.path == "post/bloom/intensity");
    CHECK(lines.lines[2].gatedBy.empty());
}

TEST_CASE("Objects keep the names they were given, in number order, and can be selected", "[ui][edit][param-tree][adr3443]") {
    const ed::ParamTree tree = ed::ParamTree::build(entries());
    const ed::TreeLines lines = open(tree, {"nodes", "nodes/Fern 2"});
    CHECK(text(lines) == std::vector<std::string>{"+ Main camera 3", "+ Post-processing 6", "+ Environment 3", "- Objects 5", "  - Fern 2 4",
                                                  "    Position", "    + Wind 3", "  + Fern 10 1", "+ Zebra 1"});
    CHECK(lines.lines[4].owner.kind == ed::OwnerKind::Node);
    CHECK(lines.lines[4].owner.name == "Fern 2");
    CHECK(lines.lines[0].owner.kind == ed::OwnerKind::Camera);
}

TEST_CASE("A search shows its matches under their headings, by name, heading or path", "[ui][edit][param-tree][adr3443]") {
    const ed::ParamTree tree = ed::ParamTree::build(entries());
    CHECK(text(open(tree, {}, "bloom thr")) == std::vector<std::string>{"- Post-processing 1", "  - Bloom 1", "    Threshold"});
    CHECK(text(open(tree, {}, "env/fog")) == std::vector<std::string>{"- Environment 2", "  - Fog 2", "    Density", "    Height"});
    CHECK(open(tree, {}, "post-processing contrast").values == 1);
    CHECK(open(tree, {}, "nothing like it").lines.empty());
}

TEST_CASE("Inside one object the open headings are said for objects in general", "[ui][edit][param-tree][adr3443]") {
    const ed::ParamTree tree = ed::ParamTree::build(entries());
    ed::TreeLinesOptions o;
    o.root = "nodes/Fern 2";
    o.keyPrefix = "node/";
    o.depth = 1;
    const std::set<std::string> skip{"nodes/Fern 2/position"};
    o.skip = &skip;
    o.isOpen = [](const std::string& key, bool) { return key == "node/wind"; };
    const ed::TreeLines lines = ed::treeLines(tree, o);
    CHECK(text(lines) == std::vector<std::string>{"  - Wind 3", "    Strength", "    Response"});
    CHECK(lines.lines[0].gate == "nodes/Fern 2/wind/enabled");
    CHECK(lines.values == 3);
    // A picker lists the switch as a value like the rest.
    o.switchesAsRows = true;
    CHECK(text(ed::treeLines(tree, o)) == std::vector<std::string>{"  - Wind 3", "    Enabled", "    Strength", "    Response"});
}

TEST_CASE("Two rows of one group never read the same", "[ui][edit][param-tree][adr3443]") {
    const ed::ParamTree tree = ed::ParamTree::build({{"water/waveHeight", "Height"}, {"water/bankHeight", "Height"}});
    CHECK(text(open(tree, {"water"})) == std::vector<std::string>{"- Water 2", "  Height", "  Bank height"});
}
