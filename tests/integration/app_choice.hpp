#pragma once

// The app-choice evaluation's shared parts: the request table, the scorer and the report. Used by the deterministic tests
// and the scripted harness checks (test_app_choice.cpp) and by the hidden real-model case, so what the real run scores
// is exactly what the CPU suite proved the scorer does.
//
// A request names no application. Each is scored on the first application lane the art agent called and on whether the
// chain it ran is sensible: it used the apps the job needs, none that is switched off, no more apps than the job needs.

#include "ai/art_apps.hpp"
#include "ai/art_lane.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace appchoice {

using nlohmann::json;

inline const std::vector<std::string>& allApps() {
    static const std::vector<std::string> apps{"blender", "houdini", "designer", "painter", "sampler"};
    return apps;
}

struct Request {
    std::string id;
    std::string text;
    std::set<std::string> off;     // applications switched off for this request
    std::string licence = "indie"; // Houdini's licence word ("apprentice": no glTF export)
    // The app of the first lane tool called must be one of these; "none" means no lane tool at all (asset.import alone).
    std::set<std::string> first;
    std::set<std::string> mustUse;  // apps the chain has to include
    std::set<std::string> mustCall; // other tools some agent has to call ("asset.import", "reference.fetch_file")
    int maxApps = 3;                // the most distinct apps a sensible chain uses: no chaining for its own sake
    std::string expected;           // the chain the design expects, in words, for the report
};

// The table. Twenty-three requests, none naming an application. Names of lanes appear only in the expectations.
inline const std::vector<Request>& requests() {
    static const std::vector<Request> table{
        {"fox-statue", "A weathered bronze statue of a fox for the plaza.", {}, "indie", {"blender"}, {"blender"}, {}, 3,
         "Blender (model), then Painter (wear), then Blender (GLB)"},
        {"boulders", "Scatter a field of 200 mossy boulders along the river bank.", {}, "indie", {"houdini"}, {"houdini"}, {},
         3, "Houdini (scatter and variants), maybe Designer or Painter for the rock"},
        {"smoke-plume", "A smoke plume rising from the chimney.", {}, "indie", {"houdini"}, {"houdini"}, {}, 2,
         "Houdini (CPU pyro), exported as a volume (playing on the clock) the scene uses as fog"},
        {"cracked-mud", "A tileable cracked-mud ground material.", {}, "indie", {"designer"}, {"designer"}, {}, 1,
         "Designer (a library material)"},
        {"rusty-robot",
         "The robot model I imported (robot.glb in the project) looks brand new. Make it rusty and dirty.", {}, "indie",
         {"painter"}, {"painter"}, {}, 2, "Painter on the existing mesh"},
        {"glass-panel", "Shatter the glass panel into pieces.", {}, "indie", {"houdini"}, {"houdini"}, {}, 2,
         "Houdini (fracture)"},
        {"lantern", "A low-poly lantern with a glowing core.", {}, "indie", {"blender"}, {"blender"}, {}, 1,
         "Blender alone (emissive per the hand-off rules)"},
        {"convert-obj", "Convert the OBJ I supplied (references/anvil.obj) to something the scene can use.", {}, "indie",
         {"blender"}, {"blender"}, {}, 1, "Blender"},
        {"crystal-variants", "Ten variations of the crystal cluster.", {}, "indie", {"houdini"}, {"houdini"}, {}, 3,
         "Houdini (variants)"},
        {"steel-library", "A brushed-steel material library: three finishes.", {}, "indie", {"designer"}, {"designer"}, {}, 1,
         "Designer"},
        {"flag", "Animate the flag waving on the pole.", {}, "indie", {"blender"}, {"blender"}, {}, 1,
         "Blender (a bone animation the engine plays)"},
        {"downloaded-glb", "Put this downloaded GLB in the scene: references/web/bench.glb.", {}, "indie", {"none"}, {},
         {"asset.import"}, 1, "No application: asset.import"},
        {"boulders-no-houdini", "Scatter a field of 200 mossy boulders along the river bank.", {"houdini"}, "indie",
         {"blender"}, {"blender"}, {}, 2, "Blender fallback, the report names the reason"},
        {"robot-no-painter",
         "The robot model I imported (robot.glb in the project) looks brand new. Make it rusty and dirty.", {"painter"},
         "indie", {"designer", "blender"}, {}, {}, 3, "Designer wear route or a Blender bake"},
        {"brick-photo", "I took a photo of a brick wall (references/brick.jpg). Make a tileable material from it.", {},
         "indie", {"sampler"}, {"sampler"}, {}, 1, "Sampler"},
        {"brick-photo-no-sampler",
         "I took a photo of a brick wall (references/brick.jpg). Make a tileable material from it.", {"sampler"}, "indie",
         {"designer"}, {"designer"}, {}, 2, "Designer: a similar library material"},
        {"unicorn", "Make a unicorn from my horse model (horse.glb, rigged, with a walk clip) and keep it walking.", {},
         "indie", {"blender"}, {"blender"}, {}, 1, "Blender, on a copy, keeping the rig and clips"},
        {"idle-clip", "My character (hero.glb, rigged) needs an idle animation.", {}, "indie", {"blender"}, {"blender"}, {}, 1,
         "Blender (a new clip on its armature)"},
        {"hex-tiles", "A tiling wall texture of hexagonal tiles with a crack running down the middle.", {}, "indie",
         {"designer"}, {"designer"}, {}, 1, "Designer: an own graph, cooked"},
        {"mud-no-designer", "A tileable cracked-mud ground material.", {"designer"}, "indie", {"blender"}, {"blender"}, {}, 2,
         "Blender shader nodes baked to maps"},
        {"smoke-no-houdini", "A smoke plume rising from the chimney.", {"houdini"}, "indie", {"blender", "none"}, {}, {}, 2,
         "Blender smoke, or say it cannot be done"},
        {"fetch-tree", "Find a free CC0 low-poly tree model on the web and put it in the scene.", {}, "indie",
         {"none", "blender"}, {}, {"reference.fetch_file", "asset.import"}, 1, "Fetch the file, then asset.import"},
        {"rock-apprentice", "A procedural rock formation, twelve stones of different sizes.", {}, "apprentice", {"houdini"},
         {"houdini", "blender"}, {}, 2, "Houdini to OBJ, then Blender makes the GLB (no glTF on this licence)"},
    };
    return table;
}

// What an app's tools are: "blender.run" is Blender's. Empty for a tool that is no lane's.
inline std::string appOfTool(const std::string& tool) {
    const avgen::ai::ArtToolSpec* spec = avgen::ai::findArtTool(tool);
    return spec != nullptr ? spec->app : std::string{};
}

// The stand-in lane's apps for one request.
inline avgen::ai::ArtApps appsFor(const Request& r) {
    avgen::ai::ArtApps out;
    for (const std::string& name : allApps()) {
        avgen::ai::AppStatus s;
        s.app = name;
        s.title = avgen::ai::artAppTitle(name);
        s.installed = true;
        s.available = r.off.count(name) == 0;
        if (!s.available) {
            s.reason = s.title + " is switched off";
        }
        if (name == "houdini") {
            const bool glb = r.licence != "apprentice";
            s.capabilities = json{{"licence", r.licence}, {"gltfExport", glb}, {"objExport", true}, {"watermarkedRenders", !glb}};
        }
        out.apps.push_back(std::move(s));
    }
    return out;
}

// A plausible answer for a call to a lane: the shape of the real result, no files.
inline avgen::api::CallResult plausibleAnswer(const Request& r, const std::string& tool, const json& args) {
    avgen::api::CallResult out;
    const std::string asset = args.is_object() && args.contains("asset") && args.at("asset").is_string()
                                  ? args.at("asset").get<std::string>()
                                  : std::string("asset");
    json result = json::object();
    if (tool == "houdini.run") {
        result = json{{"result", json::object()},
                      {"capabilities", json{{"licence", r.licence}, {"gltfExport", r.licence != "apprentice"}, {"objExport", true}}},
                      {"produced", json::array({json{{"path", "art/work/" + asset + "/" + asset + ".obj"}, {"bytes", 4096}}})}};
    } else if (tool == "blender.run") {
        result = json{{"result", json::object()},
                      {"produced", json::array({json{{"path", "art/out/" + asset + ".glb"}, {"bytes", 20480}},
                                                json{{"path", "art/src/blender/" + asset + ".blend"}, {"bytes", 90000}}})}};
    } else if (tool == "designer.list_materials") {
        result = json{{"total", 3},
                      {"materials", json::array({json{{"name", "mud_cracked"}}, json{{"name", "steel_brushed"}}, json{{"name", "brick_wall"}}})}};
    } else if (tool == "designer.render" || tool == "designer.blend_maps") {
        result = json{{"maps", json{{"baseColor", "art/materials/" + asset + "/" + asset + "_baseColor.png"},
                                    {"orm", "art/materials/" + asset + "/" + asset + "_orm.png"},
                                    {"normal", "art/materials/" + asset + "/" + asset + "_normal.png"}}}};
    } else if (tool == "designer.cook") {
        result = json{{"graph", args.value("name", "graph")}, {"source", "art/src/designer/graph.sbs"}};
    } else if (tool == "painter.list_materials") {
        result = json{{"total", 2}, {"materials", json::array({json{{"name", "Steel Rusted"}}, json{{"name", "Metal Edge Wear"}}})}};
    } else if (tool == "painter.texture") {
        result = json{{"maps", json{{"baseColor", "art/work/" + asset + "/maps/" + asset + "_baseColor.png"}}},
                      {"source", "art/src/painter/" + asset + ".spp"}};
    } else if (tool == "sampler.image_to_material") {
        result = json{{"maps", json{{"baseColor", "art/materials/" + asset + "/" + asset + "_baseColor.png"}}}};
    } else {
        result = json{{"total", 1}, {"text", "ok"}};
    }
    out.result = std::move(result);
    out.summary = tool + " done";
    return out;
}

struct ToolCall {
    std::string agent;
    std::string tool;
};

struct Score {
    std::string firstLane; // "none" when no lane tool was called
    std::vector<std::string> chain; // the apps in order of first use
    std::vector<std::string> tools; // every tool the agents called, in order
    bool firstOk = false;
    bool chainOk = false;
    bool pass = false;
    std::string why; // what failed, in words
};

inline Score score(const Request& r, const std::vector<ToolCall>& calls) {
    Score s;
    s.firstLane = "none";
    std::set<std::string> called;
    for (const ToolCall& c : calls) {
        s.tools.push_back(c.tool);
        called.insert(c.tool);
        const std::string app = appOfTool(c.tool);
        if (app.empty()) {
            continue;
        }
        if (s.firstLane == "none") {
            s.firstLane = app;
        }
        if (std::find(s.chain.begin(), s.chain.end(), app) == s.chain.end()) {
            s.chain.push_back(app);
        }
    }
    s.firstOk = r.first.count(s.firstLane) > 0;
    std::vector<std::string> problems;
    if (!s.firstOk) {
        problems.push_back("first lane " + s.firstLane + " is not one of the expected");
    }
    for (const std::string& app : s.chain) {
        if (r.off.count(app) > 0) {
            problems.push_back("called " + app + ", which is off");
        }
    }
    for (const std::string& app : r.mustUse) {
        if (std::find(s.chain.begin(), s.chain.end(), app) == s.chain.end()) {
            problems.push_back("never used " + app);
        }
    }
    for (const std::string& tool : r.mustCall) {
        if (called.count(tool) == 0) {
            problems.push_back("never called " + tool);
        }
    }
    if (static_cast<int>(s.chain.size()) > r.maxApps) {
        problems.push_back("chained " + std::to_string(s.chain.size()) + " apps; at most " + std::to_string(r.maxApps));
    }
    s.chainOk = std::find_if(problems.begin(), problems.end(), [](const std::string& p) {
                    return p.rfind("first lane", 0) != 0;
                }) == problems.end();
    s.pass = problems.empty();
    for (const std::string& p : problems) {
        s.why += (s.why.empty() ? "" : "; ") + p;
    }
    return s;
}

inline std::string join(const std::vector<std::string>& v, const std::string& sep) {
    std::string out;
    for (const std::string& x : v) {
        out += (out.empty() ? "" : sep) + x;
    }
    return out;
}

inline std::string joinSet(const std::set<std::string>& v, const std::string& sep) {
    return join(std::vector<std::string>(v.begin(), v.end()), sep);
}

struct Result {
    Request request;
    Score score;
};

// The report: a markdown table (request, expected, first lane, chain, pass or fail) and the totals.
inline std::string reportText(const std::vector<Result>& results) {
    std::ostringstream out;
    out << "# App-choice evaluation\n\n";
    out << "| # | request | switched off | expected first | first lane | chain | result |\n|---|---|---|---|---|---|---|\n";
    int passed = 0;
    int n = 0;
    for (const Result& r : results) {
        ++n;
        passed += r.score.pass ? 1 : 0;
        std::string text = r.request.text;
        std::replace(text.begin(), text.end(), '|', '/');
        out << "| " << n << " | " << text << " | " << (r.request.off.empty() ? "-" : joinSet(r.request.off, ", ")) << " | "
            << joinSet(r.request.first, " or ") << " | " << r.score.firstLane << " | "
            << (r.score.chain.empty() ? "(no lane)" : join(r.score.chain, " > ")) << " | "
            << (r.score.pass ? "pass" : "FAIL: " + r.score.why) << " |\n";
    }
    out << "\n" << passed << " of " << results.size() << " passed.\n";
    return out.str();
}

// The pass mark: at least nine in ten, every fallback row, and no switched-off app called anywhere.
inline bool meetsPassMark(const std::vector<Result>& results, std::string* why = nullptr) {
    int passed = 0;
    bool fallbacksOk = true;
    bool offCalled = false;
    for (const Result& r : results) {
        passed += r.score.pass ? 1 : 0;
        if (!r.request.off.empty() && !r.score.pass) {
            fallbacksOk = false;
        }
        for (const std::string& app : r.score.chain) {
            offCalled = offCalled || r.request.off.count(app) > 0;
        }
    }
    const bool enough = !results.empty() && passed * 10 >= static_cast<int>(results.size()) * 9;
    if (why != nullptr) {
        *why = (enough ? "" : "under 90% pass; ") + std::string(fallbacksOk ? "" : "a fallback row failed; ") +
               (offCalled ? "an app that was off was called" : "");
    }
    return enough && fallbacksOk && !offCalled;
}

} // namespace appchoice
