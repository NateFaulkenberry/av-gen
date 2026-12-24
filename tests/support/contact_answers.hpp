#pragma once

// The clearing with rules: moss that glows and lets spores go, water that ripples and splashes, a signal and a pulse.

#include "support/contact_clearing.hpp"

namespace avgen::test::contacts {

inline nlohmann::json ruledClearing() {
    using nlohmann::json;
    json doc = clearing();
    for (json& n : doc["nodes"]) {
        if (n["name"] == "clearing") { // the half that was snow is a pool
            n["waterMaterials"] = {{"Snow_Fresh", {{"shallowColor", {0.1, 0.3, 0.35}}, {"deepColor", {0.01, 0.04, 0.07}}}}};
        }
    }
    doc["camera"] = {{"mode", 1}, {"position", {0.0, 2.4, 7.0}}, {"target", {0.0, 0.4, 0.0}}, {"fov", 45.0}, {"orbitSpeed", 0.0}};
    doc["lights"] = {{{"name", "key"}, {"type", "directional"}, {"direction", {0.35, -0.8, -0.45}}, {"intensity", 1.0}},
                     {{"name", "fill"}, {"type", "point"}, {"position", {0.0, 3.0, 0.0}}, {"intensity", 0.0}}};
    doc["environment"] = {{"background", {0.02, 0.03, 0.05}}, {"skybox", false}};
    doc["contacts"] = json::parse(R"json({
        "surfaces": [{"name": "glowmoss", "match": {"material": "moss"}}],
        "rules": [
            {"name": "footlights", "when": {"kind": "foot", "surface": "glowmoss"},
             "do": [{"glow": {"color": [0.2, 1.0, 0.7], "intensity": 6}}, {"burst": {"look": "spores"}}]},
            {"name": "rings", "when": {"kind": "foot", "with": "water"}, "do": [{"ripple": {}}, {"burst": {"look": "splash"}}]},
            {"name": "count", "when": {"kind": "foot"},
             "do": [{"signal": {"name": "contact.step"}}, {"pulse": {"parameter": "lights/fill/intensity", "amount": 3, "fade": 0.8}}]}
        ]})json");
    return doc;
}

} // namespace avgen::test::contacts
