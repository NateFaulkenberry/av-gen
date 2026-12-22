// Substance 3D Designer on the art lane: what Studio does around Designer's command-line tools, without running them.
//
//   - reading `sbsrender info` (graphs, settings, outputs, presets) and `sbsrender render`'s report after its log lines;
//   - the normal map's convention measured against the height map, both ways, and the flip to OpenGL;
//   - packing occlusion, roughness and metallic into one ORM map, with glTF's defaults for a missing one;
//   - the shared map names, and the tool table (schemas, annotations, text an agent reads);
//   - an agent-written graph checked before it is compiled (form, size, the files it refers to), the cooker's complaint
//     made short, and an HTML help page turned to text.

#include "ai/designer_lane.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <regex>

using namespace avgen;
using nlohmann::json;

namespace {

// The text Designer 16's `sbsrender info` prints, trimmed (two graphs, an output with no usage, a preset with spaces).
constexpr const char* kInfo = R"(GRAPH-URL pkg://rock_face
  INPUT $outputsize INTEGER2
  INPUT $randomseed INTEGER1
  INPUT rock_color FLOAT3
  INPUT rock_roughness FLOAT1
  INPUT channel_height INTEGER1
  INPUT label STRING
  INPUT curvature IMAGE
  OUTPUT basecolor baseColor
  OUTPUT normal normal
  OUTPUT mask
  PRESET Red Stone
  PRESET Default

GRAPH-URL pkg://rock_face_dry
  INPUT $outputsize INTEGER2
  OUTPUT basecolor baseColor
)";

scene::TextureData image(std::uint32_t w, std::uint32_t h, const std::function<std::array<std::uint8_t, 3>(int, int)>& f) {
    scene::TextureData t;
    t.width = w;
    t.height = h;
    t.data.resize(static_cast<std::size_t>(w) * h * 4);
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            const auto c = f(static_cast<int>(x), static_cast<int>(y));
            std::uint8_t* p = &t.data[(static_cast<std::size_t>(y) * w + x) * 4];
            p[0] = c[0];
            p[1] = c[1];
            p[2] = c[2];
            p[3] = 255;
        }
    }
    return t;
}

double bump(int x, int y, int n) { return 0.5 + 0.45 * std::sin(2 * 3.14159265 * 2 * x / n) * std::sin(2 * 3.14159265 * 2 * y / n); }

// A height map and the normal map made from it, green up the image (OpenGL) or down (DirectX).
std::pair<scene::TextureData, scene::TextureData> surface(int n, bool directx) {
    auto height = image(n, n, [n](int x, int y) {
        const auto v = static_cast<std::uint8_t>(std::lround(bump(x, y, n) * 255));
        return std::array<std::uint8_t, 3>{v, v, v};
    });
    auto normal = image(n, n, [n, directx](int x, int y) {
        const double dy = (bump(x, y + 1, n) - bump(x, y - 1, n)) * n / 8.0;
        const double g = std::clamp(directx ? -dy : dy, -1.0, 1.0);
        return std::array<std::uint8_t, 3>{128, static_cast<std::uint8_t>(std::lround(127.5 + 127.5 * g)), 255};
    });
    return {std::move(normal), std::move(height)};
}

} // namespace

TEST_CASE("sbsrender info: graphs, settings without the built-ins, outputs with and without a usage, presets with spaces",
          "[ai][art][designer]") {
    const auto graphs = ai::parseSbsrenderInfo(kInfo);
    REQUIRE(graphs);
    REQUIRE(graphs->size() == 2);
    const ai::SbsarGraph& g = graphs->front();
    CHECK(g.url == "pkg://rock_face");
    CHECK(g.name == "rock_face");
    REQUIRE(g.inputs.size() == 5); // $outputsize and $randomseed are designer.render's size and seed
    CHECK(g.input("$outputsize") == nullptr);
    REQUIRE(g.input("rock_color") != nullptr);
    CHECK(g.input("rock_color")->arity() == 3);
    CHECK_FALSE(g.input("rock_color")->isInteger());
    CHECK(g.input("channel_height")->isInteger());
    CHECK(g.input("channel_height")->arity() == 1);
    CHECK(g.input("label")->arity() == 0);
    CHECK(g.input("curvature")->isImage());
    REQUIRE(g.outputs.size() == 3);
    CHECK(g.output("mask")->usage.empty());
    CHECK(g.presets == std::vector<std::string>{"Red Stone", "Default"});
    CHECK((*graphs)[1].name == "rock_face_dry");

    const json j = g.toJson();
    CHECK(j.at("settings").size() == 4);
    CHECK(j.at("imageInputs") == json::array({"curvature"}));
    CHECK(j.at("outputs")[0].at("map") == "baseColor");
    CHECK(j.at("outputs")[2].at("map") == "mask"); // no usage: named by its identifier

    CHECK_FALSE(ai::parseSbsrenderInfo("[ERROR] cannot open file\n"));
}

TEST_CASE("sbsrender render's report: the JSON after the log lines; outputs by graph, usage and file", "[ai][art][designer]") {
    const std::string text = "[WARNING][Substance] Failed to select a suitable GPU adapter\n"
                             "[INFO] value [1, 2] for $outputsize\n"
                             "[\n"
                             "    {\n"
                             "        \"identifier\": \"rock_face\",\n"
                             "        \"outputs\": [\n"
                             "            {\"identifier\": \"basecolor\", \"label\": \"Base Color\", \"type\": \"image\", "
                             "\"uid\": 1, \"usages\": [\"baseColor\"], \"value\": \"/tmp/r/basecolor.png\"},\n"
                             "            {\"identifier\": \"mask\", \"label\": \"Mask\", \"type\": \"image\", \"uid\": 2, "
                             "\"usages\": [], \"value\": \"/tmp/r/mask.png\"}\n"
                             "        ]\n"
                             "    }\n"
                             "]\n";
    const auto out = ai::parseSbsrenderResult(text);
    REQUIRE(out);
    REQUIRE(out->size() == 2);
    CHECK((*out)[0].graph == "rock_face");
    CHECK((*out)[0].id == "basecolor");
    CHECK((*out)[0].usages == std::vector<std::string>{"baseColor"});
    CHECK((*out)[0].file == "/tmp/r/basecolor.png");
    CHECK((*out)[1].usages.empty());
    CHECK_FALSE(ai::parseSbsrenderResult("[ERROR][sbsrender] Result cannot be saved\n"));
    CHECK_FALSE(ai::parseSbsrenderResult("log\n[\n{ not json\n"));
}

TEST_CASE("The normal map's convention is measured against its height map, both ways; a flat map is not called",
          "[ai][art][designer]") {
    auto [dx, heightA] = surface(64, true);
    auto [gl, heightB] = surface(64, false);
    CHECK(ai::measureNormalConvention(dx, heightA) == ai::NormalConvention::DirectX);
    CHECK(ai::measureNormalConvention(gl, heightB) == ai::NormalConvention::OpenGL);

    // The flip turns one into the other, and only the green channel moves.
    scene::TextureData flipped = dx;
    ai::flipNormalGreen(flipped);
    CHECK(ai::measureNormalConvention(flipped, heightA) == ai::NormalConvention::OpenGL);
    for (std::size_t i = 0; i < dx.data.size(); i += 4) {
        REQUIRE(flipped.data[i] == dx.data[i]);
        REQUIRE(flipped.data[i + 1] == 255 - dx.data[i + 1]);
        REQUIRE(flipped.data[i + 2] == dx.data[i + 2]);
    }

    const auto flat = image(64, 64, [](int, int) { return std::array<std::uint8_t, 3>{128, 128, 255}; });
    CHECK(ai::measureNormalConvention(flat, heightA) == ai::NormalConvention::Unknown);
    const auto level = image(64, 64, [](int, int) { return std::array<std::uint8_t, 3>{90, 90, 90}; });
    CHECK(ai::measureNormalConvention(dx, level) == ai::NormalConvention::Unknown);
    auto [small, smallHeight] = surface(32, true);
    CHECK(ai::measureNormalConvention(small, heightA) == ai::NormalConvention::Unknown); // sizes differ
    CHECK(std::string(ai::normalConventionName(ai::NormalConvention::DirectX)) == "directx");
}

TEST_CASE("ORM packing: R occlusion, G roughness, B metallic; glTF's defaults for a missing map; glossiness inverted",
          "[ai][art][designer]") {
    const auto grey = [](std::uint8_t v) {
        return image(4, 4, [v](int, int) { return std::array<std::uint8_t, 3>{v, v, v}; });
    };
    const auto ao = grey(100);
    const auto rough = grey(200);
    const auto metal = grey(30);
    const auto gloss = grey(50);

    auto all = ai::packOrm(&ao, &rough, &metal, nullptr);
    REQUIRE(all);
    CHECK(all->width == 4);
    CHECK(all->data[0] == 100);
    CHECK(all->data[1] == 200);
    CHECK(all->data[2] == 30);
    CHECK(all->data[3] == 255);

    auto onlyRough = ai::packOrm(nullptr, &rough, nullptr, nullptr);
    REQUIRE(onlyRough);
    CHECK(onlyRough->data[0] == 255); // no occlusion: fully lit
    CHECK(onlyRough->data[2] == 0);   // no metallic: dielectric

    auto glossy = ai::packOrm(nullptr, nullptr, nullptr, &gloss);
    REQUIRE(glossy);
    CHECK(glossy->data[1] == 205);
    auto both = ai::packOrm(nullptr, &rough, nullptr, &gloss);
    REQUIRE(both);
    CHECK(both->data[1] == 200); // roughness wins

    CHECK_FALSE(ai::packOrm(nullptr, nullptr, nullptr, nullptr));
    const auto big = image(8, 8, [](int, int) { return std::array<std::uint8_t, 3>{0, 0, 0}; });
    CHECK_FALSE(ai::packOrm(&ao, &big, nullptr, nullptr));
}

TEST_CASE("Shared map names for Substance's output usages", "[ai][art][designer]") {
    CHECK(ai::mapSuffixForUsage("baseColor") == "baseColor");
    CHECK(ai::mapSuffixForUsage("ambientOcclusion") == "orm");
    CHECK(ai::mapSuffixForUsage("roughness") == "orm");
    CHECK(ai::mapSuffixForUsage("metallic") == "orm");
    CHECK(ai::mapSuffixForUsage("glossiness") == "orm");
    CHECK(ai::mapSuffixForUsage("normal") == "normal");
    CHECK(ai::mapSuffixForUsage("emissive") == "emissive");
    CHECK(ai::mapSuffixForUsage("height") == "height");
    CHECK(ai::mapSuffixForUsage("opacity") == "opacity");
    CHECK(ai::mapSuffixForUsage("diffuse").empty());
    CHECK(ai::mapSuffixForUsage("specular").empty());
    CHECK(ai::mapSuffixForUsage("").empty());
}

TEST_CASE("The designer tools: schemas, annotations, and text an agent reads with no development wording",
          "[ai][art][designer]") {
    const auto tools = ai::designerToolDefinitions();
    REQUIRE(tools.size() == 11);
    for (const char* name : {"designer.list_materials", "designer.info", "designer.render", "designer.cook",
                             "designer.bake_mesh_maps", "designer.blend_maps", "designer.search_docs",
                             "designer.read_doc", "designer.inspect_graph", "designer.node_catalogue",
                             "designer.edit_graph"}) {
        CHECK(ai::isDesignerTool(name));
    }
    CHECK_FALSE(ai::isDesignerTool("blender.run"));
    for (const ai::Tool& t : tools) {
        INFO(t.definition.name);
        CHECK(t.definition.inputSchema.at("type") == "object");
        CHECK(t.definition.inputSchema.at("additionalProperties") == false);
        // No decision numbers, no user paths, no dev wording in what the agent reads.
        const std::string text = t.definition.description + t.definition.inputSchema.dump();
        CHECK_FALSE(std::regex_search(text, std::regex("ADR|/Users/|TODO|stub", std::regex::icase)));
        const ai::DesignerToolSpec* spec = ai::findDesignerTool(t.definition.name);
        REQUIRE(spec != nullptr);
        CHECK(t.definition.annotations.readOnly == spec->readOnly);
        // A Designer tool never runs during a show.
        if (spec->launchesApp) {
            CHECK(t.definition.annotations.supportsCancellation);
        }
        CHECK(static_cast<bool>(t.execute));
    }
    const json render = tools[2].definition.inputSchema;
    CHECK(render.at("required") == json::array({"material", "name"}));
    CHECK(render.at("properties").at("size").at("maximum") == 4096);
    CHECK(render.at("properties").at("params").at("additionalProperties") == true);
    // Blending two map sets runs in Studio, not in a Designer tool: nothing to cut off when a show starts.
    const ai::DesignerToolSpec* blend = ai::findDesignerTool("designer.blend_maps");
    REQUIRE(blend != nullptr);
    CHECK_FALSE(blend->launchesApp);
    CHECK_FALSE(blend->readOnly);
    // Reading Designer's docs starts no process and writes nothing: safe during a show.
    for (const char* name : {"designer.search_docs", "designer.read_doc"}) {
        INFO(name);
        const ai::DesignerToolSpec* docs = ai::findDesignerTool(name);
        REQUIRE(docs != nullptr);
        CHECK(docs->readOnly);
        CHECK_FALSE(docs->launchesApp);
        for (const ai::Tool& t : tools) {
            if (t.definition.name == name) {
                CHECK(t.definition.annotations.liveShow == ai::LiveShow::Safe);
            }
        }
    }
    // Reading a graph and the catalogue start no process and write nothing; editing one compiles and renders.
    for (const char* name : {"designer.inspect_graph", "designer.node_catalogue"}) {
        const ai::DesignerToolSpec* spec = ai::findDesignerTool(name);
        REQUIRE(spec != nullptr);
        CHECK(spec->readOnly);
        CHECK_FALSE(spec->launchesApp);
    }
    const ai::DesignerToolSpec* edit = ai::findDesignerTool("designer.edit_graph");
    REQUIRE(edit != nullptr);
    CHECK_FALSE(edit->readOnly);
    CHECK(edit->launchesApp);
    // designer.cook takes a path under art/src or a graph written through the call, with its name.
    for (const ai::Tool& t : tools) {
        if (t.definition.name == "designer.cook") {
            const json& props = t.definition.inputSchema.at("properties");
            CHECK(props.contains("sbs"));
            CHECK(props.contains("xml"));
            CHECK(props.contains("name"));
            CHECK_FALSE(t.definition.inputSchema.contains("required"));
        }
    }
}

namespace {
std::string graphWith(const std::string& inside) {
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<package>\n<identifier v=\"g\"/>\n" + inside + "\n</package>\n";
}
} // namespace

TEST_CASE("An agent-written .sbs is checked before it is compiled: form, size and every file it refers to",
          "[ai][art][designer][security]") {
    const std::filesystem::path project = "/Users/someone/proj";
    const std::filesystem::path sbs = project / "art/src/designer/g.sbs";
    CHECK(ai::checkSbsGraph(graphWith("<content/>"), sbs, project));
    // Comments, CDATA, entities and both quote styles are XML.
    CHECK(ai::checkSbsGraph(graphWith("<!-- note --><content><desc v='a &amp; b &#38; &#x26;'/><![CDATA[<x>]]></content>"),
                            sbs, project));
    // Designer's own packages and resources, the package itself, a file beside it, or one deeper in the project.
    CHECK_FALSE(ai::checkSbsGraph(graphWith("<content><resource><filepath v=\"../../work/crate/maps/ao.png\"/></resource>"
                                            "</content>"),
                                  sbs, project)); // `..` is refused even when it would land inside
    CHECK(ai::checkSbsGraph(graphWith("<dependencies><dependency><filename v=\"sbs://pattern_shape.sbs\"/></dependency>"
                                      "<dependency><filename v=\"?himself\"/></dependency>"
                                      "<dependency><filename v=\"shared.sbs\"/></dependency>"
                                      "<dependency><filename v=\"/Users/someone/proj/art/src/designer/x.sbs\"/></dependency>"
                                      "</dependencies><content><resource><filepath v=\"sbs://resources/perm.png\"/>"
                                      "</resource><resource><filepath v=\"textures/ao.png\"/></resource></content>"),
                            sbs, project));

    const auto why = [&](const std::string& xml) {
        const auto r = ai::checkSbsGraph(xml, sbs, project);
        REQUIRE_FALSE(r);
        return r.error().message;
    };
    CHECK(why(graphWith("<dependencies><dependency><filename v=\"/etc/x.sbs\"/></dependency></dependencies>"))
              .find("outside the project") != std::string::npos);
    CHECK(why(graphWith("<dependencies><dependency><filename v=\"/Users/someone/proj2/x.sbs\"/></dependency></dependencies>"))
              .find("outside the project") != std::string::npos);
    CHECK(why(graphWith("<content><resource><filepath v=\"file:///etc/hosts\"/></resource></content>")).find("file:") !=
          std::string::npos);
    CHECK(why(graphWith("<content><resource><filepath v=\"sbs://..\\..\\x.png\"/></resource></content>")).find("..") !=
          std::string::npos);
    CHECK(why(graphWith("<content><resource><filepath v=\"https://example.com/x.png\"/></resource></content>"))
              .find("https:") != std::string::npos);
    // A reference names its line.
    CHECK(why(graphWith("<dependencies>\n<dependency>\n<filename v=\"../x.sbs\"/></dependency></dependencies>"))
              .find("line 6") != std::string::npos);

    // Form: the line of the first fault.
    CHECK(why("<?xml version=\"1.0\"?>\n<package>\n<a>\n</b>\n</package>").find("line 4") != std::string::npos);
    CHECK(why("<?xml version=\"1.0\"?>\n<package>\n<a v=x/>\n</package>").find("line 3") != std::string::npos);
    CHECK(why("<?xml version=\"1.0\"?>\n<package>\n<a v=\"&bogus;\"/>\n</package>").find("line 3") != std::string::npos);
    CHECK(why("<?xml version=\"1.0\"?>\n<package>\n<a>\n").find("never closed") != std::string::npos);
    CHECK(why("<?xml version=\"1.0\"?><package/><package/>").find("one") != std::string::npos);
    CHECK(why("<?xml version=\"1.0\"?><graph/>").find("<package>") != std::string::npos);
    CHECK(why("<!DOCTYPE package><package/>").find("DOCTYPE") != std::string::npos);
    CHECK(why("").find("empty") != std::string::npos);
    CHECK(why(std::string(ai::kSbsMaxBytes + 1, ' ')).find("MB") != std::string::npos);
}

TEST_CASE("The cooker's complaint, short: its error lines, no prefixes, paths relative to the project, a few lines at most",
          "[ai][art][designer]") {
    const std::filesystem::path project = "/Users/someone/proj";
    const std::filesystem::path packages = "/Applications/Designer.app/Contents/Resources/packages";
    // What Designer 16.1.2's sbscooker printed for a widget without its options (measured), after a long log.
    std::string out;
    for (int i = 0; i < 200; ++i) {
        out += "[INFO][SBSCooker] Loading package dependency " + std::to_string(i) + "\n";
    }
    const std::string err = "[WARNING][SBSDataControl/SBSImporter]Xml read error :\n"
                            "Reading Xml Error: invalid member defaultWidget (line=21, column=48)\n"
                            "[ERROR][SBSCooker]Fail to read package '/Users/someone/proj/art/src/designer/g.sbs' (uid=0)\n"
                            "[ERROR][SBSCooker]      Xml read error :\n"
                            "Reading Xml Error: invalid member defaultWidget (line=21, column=48)\n"
                            "[ERROR][SBSCooker]      Failed to create package\n"
                            "[ERROR][SBSCooker](Error 6) Cannot open the package\n"
                            "[ERROR][SBSCooker]Cooking fail [Error 6]\n"
                            "[ERROR][SBSCooker]Maybe built-in packages location is not found or some aliases are not defined.\n";
    const std::string m = ai::tidyCookerMessage(out, err, project, packages);
    INFO(m);
    CHECK(m == "Fail to read package 'art/src/designer/g.sbs': invalid member defaultWidget (line 21, column 48)");

    // A Designer package that does not exist is named as the graph names it.
    const std::string missing = ai::tidyCookerMessage(
        {},
        "[ERROR][SBSCooker]The package /Applications/Designer.app/Contents/Resources/packages/does_not_exist.sbs could "
        "not be found. The file may be missing, or an alias may be incorrectly specified.\n"
        "[ERROR][SBSCooker](Error 6) Cannot open the package\n[ERROR][SBSCooker]Cooking fail [Error 6]\n",
        project, packages);
    INFO(missing);
    CHECK(missing.find("The package sbs://does_not_exist.sbs could not be found.") == 0);
    CHECK(missing.find("Cooking fail") == std::string::npos);

    // Only the generic lines: they are what there is.
    CHECK(ai::tidyCookerMessage({}, "[ERROR][SBSCooker]Cooking fail [Error 6]\n", project, packages) ==
          "Cooking fail [Error 6]");
    // Many error lines: the first three and a count of the rest.
    std::string many;
    for (int i = 0; i < 50; ++i) {
        many += "[ERROR][Cooker]fault number " + std::to_string(i) + " " + std::string(30, 'z') + "\n";
    }
    const std::string capped = ai::tidyCookerMessage({}, many, project, packages);
    CHECK(capped.find("fault number 0") != std::string::npos);
    CHECK(capped.find("fault number 3 ") == std::string::npos);
    CHECK(capped.find("47 more") != std::string::npos);
    CHECK(capped.size() < 400);
    // Nothing it said is an error: nothing to tidy.
    CHECK(ai::tidyCookerMessage("all good\n", "[WARNING][Cooker]minor\n", project, packages).empty());
}

TEST_CASE("An HTML help page as text", "[ai][art][designer]") {
    const std::string t = ai::htmlToText(
        "<html><head><title>T</title><style>p{color:red}</style><script>var x = '<p>';</script></head>"
        "<body><h1>Heading</h1><p>One &amp; two &lt;three&gt; &quot;four&quot; &#39;five&#39; &#x41;</p>"
        "<ul><li>first</li><li>second</li></ul><pre>a = 1\n    b = 2</pre><p>tail</p></body></html>");
    INFO(t);
    CHECK(t.find("Heading\n") != std::string::npos);
    CHECK(t.find("One & two <three> \"four\" 'five' A") != std::string::npos);
    CHECK(t.find("first\n") != std::string::npos);
    CHECK(t.find("a = 1\n    b = 2") != std::string::npos);
    CHECK(t.find("color") == std::string::npos);
    CHECK(t.find("var x") == std::string::npos);
    CHECK(t.find("<") == t.find("<three>"));
}
