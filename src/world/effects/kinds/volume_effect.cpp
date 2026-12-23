// The placed volume with its own colour (ADR-3176): the fifth placed medium, beside the fog bank, the cosmic vortex and
// the tornado.
//
// **What it is.** A box in the world that holds a grid of densities -- a Houdini smoke or pyro, still or moving -- and
// draws it as a medium of its own: its own albedo, its own density, its own emission (optionally following a second
// "temperature" grid), and its own self-shadow, beside the scene's ordinary fog. Several can stand in one scene (the
// march seats `kMaxMedia` placed media in all, of every kind).
//
// **Where its numbers come from.** The grid is an ordinary scene grid (a scalar `GridField`, ADR-3145: `initialFile`
// for a still volume, `framesFile` for a moving one, ADR-3148), named here by `grid`. So a volume's file loading, its
// frame-for-the-clock rule (a pure function of the scene clock: seek equals play), its memory budget and its refusals
// are the grid's, written once. The box stretches the grid's data over itself: the grid's own bounds say what the data
// covers, this effect's box says where it stands and how big it is.
//
// **Lane map** (`shaders/volume.wgsl` reads these by index; lane 15 is the kind tag, never written here):
//   0  centre.xyz, bound radius (half the box's horizontal diagonal; 0 is off, and it is the gate)
//   1  half-extents xyz, extinction per metre at grid value 1 (times the lifecycle envelope)
//   2  albedo rgb, scene-light scattering weight
//   3  emission rgb (colour x strength x envelope), how much the emission follows the temperature grid
//   4  density grid slot, temperature grid slot (both -1 here; the renderer resolves the names), self-shadow strength
//   5  cos(yaw), sin(yaw)

#include "core/error.hpp"
#include "world/effects/effect_registry.hpp"

#include <glm/glm.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>

namespace avgen::world {
namespace {

using E = EffectInstance;

float storedOf(const E& e, const char* leaf, float fallback) {
    std::string key = "volume/";
    key.append(leaf);
    return e.values.getFloat(key, fallback);
}

constexpr EffectField kFields[] = {
    // ---- Placement. The box the density lives in.
    storedFloat("centerX", "Centre X", 0.0f, -1e5f, 1e5f, -2000.0f, 2000.0f).fmt("%.1f m").main().sec("Placement"),
    storedFloat("centerY", "Centre Y", 10.0f, -1e5f, 1e5f, -500.0f, 1000.0f).fmt("%.1f m").main(),
    storedFloat("centerZ", "Centre Z", 0.0f, -1e5f, 1e5f, -2000.0f, 2000.0f).fmt("%.1f m").main(),
    storedFloat("sizeX", "Width", 20.0f, 0.1f, 20000.0f, 1.0f, 400.0f).fmt("%.1f m").main()
        .tooltip("How wide the box is, along its own X. The grid's data is stretched over the whole box."),
    storedFloat("sizeY", "Height", 20.0f, 0.1f, 20000.0f, 1.0f, 400.0f).fmt("%.1f m").main(),
    storedFloat("sizeZ", "Depth", 20.0f, 0.1f, 20000.0f, 1.0f, 400.0f).fmt("%.1f m").main(),
    storedFloat("yaw", "Turn", 0.0f, -180.0f, 180.0f, -180.0f, 180.0f).fmt("%.0f deg").main()
        .tooltip("Turns the box about the vertical."),

    // ---- Density.
    storedFloat("density", "Density", 1.0f, 0.0f, 32.0f, 0.0f, 8.0f).main().sec("Smoke")
        .tooltip("How much of what is behind it the volume hides, looking through its longest side where the grid reads\n"
                 "1. It means the same at any box size. A grid whose values run higher than 1 is denser than this says."),
    storedColor("color", "Colour", glm::vec3(0.78f, 0.78f, 0.80f)).main()
        .tooltip("The colour the volume scatters light with. It tints the light the scene's lights give it, so a dark\n"
                 "colour is a dark smoke and a saturated one is a coloured smoke."),
    storedFloat("scatter", "Lit by the scene", 1.0f, 0.0f, 4.0f, 0.0f, 2.0f).main()
        .tooltip("How much of the scene's light the volume takes. 0 is a volume that only glows."),

    // ---- Emission.
    storedColor("emissionColor", "Glow colour", glm::vec3(1.0f, 0.45f, 0.12f)).main().sec("Glow")
        .tooltip("The colour the volume gives off by itself, with no light on it."),
    storedFloat("emission", "Glow", 0.0f, 0.0f, 64.0f, 0.0f, 8.0f).main()
        .tooltip("How brightly the volume glows. 0 is none. It lights nothing else; it is only seen."),
    storedFloat("heat", "Glow follows temperature", 1.0f, 0.0f, 1.0f, 0.0f, 1.0f).main()
        .tooltip("With a temperature grid named below, 1 makes the glow follow it (hot parts glow, cool parts do not)\n"
                 "and 0 makes the glow even across the smoke. Nothing happens without a temperature grid."),

    // ---- Shadow.
    storedFloat("selfShadow", "Self shadow", 0.0f, 0.0f, 4.0f, 0.0f, 2.0f).main().sec("Shadow")
        .tooltip("How much the volume shades itself from the scene's lights: its far side darkens. 0 is off, and it is\n"
                 "off by default because it costs the march extra samples where the volume is."),
};

constexpr EffectTextField kTexts[] = {
    {"grid", "Grid",
     "The density grid this volume draws: a field of the scene that reads a grid (a Houdini volume is imported as one).\n"
     "Nothing is drawn until one is named.",
     EffectTextKind::GridField},
    {"temperatureGrid", "Temperature grid",
     "Optional. A second grid whose values say how hot each point is; the glow follows it. Leave empty for an even glow.",
     EffectTextKind::GridField},
};

constexpr const char* kStyleNames[] = {"Smoke", "Steam", "Embers"};
void setLook(E& e, glm::vec3 colour, float density, float scatter, float glow, glm::vec3 glowColour,
             float shadow, const char* name) {
    e.values.setColor("volume/color", colour);
    e.values.setFloat("volume/density", density);
    e.values.setFloat("volume/scatter", scatter);
    e.values.setFloat("volume/emission", glow);
    e.values.setColor("volume/emissionColor", glowColour);
    e.values.setFloat("volume/selfShadow", shadow);
    e.style = name;
}
void styleSmoke(E& e) { setLook(e, {0.30f, 0.30f, 0.32f}, 1.5f, 1.0f, 0.0f, {1.0f, 0.45f, 0.12f}, 0.0f, kStyleNames[0]); }
void styleSteam(E& e) { setLook(e, {0.92f, 0.94f, 0.96f}, 0.7f, 1.2f, 0.0f, {1.0f, 0.45f, 0.12f}, 0.0f, kStyleNames[1]); }
void styleEmbers(E& e) { setLook(e, {0.18f, 0.12f, 0.10f}, 1.0f, 0.6f, 3.0f, {1.0f, 0.42f, 0.10f}, 0.0f, kStyleNames[2]); }
constexpr EffectStyle kStyles[] = {{kStyleNames[0], styleSmoke}, {kStyleNames[1], styleSteam},
                                   {kStyleNames[2], styleEmbers}};

constexpr EffectRoute kRoutes[] = {
    {"audio.bass", "density", 0.25f, 90.0f, 500.0f},
    {"beat.pulse", "emission", 0.5f, 12.0f, 300.0f},
};

E make(std::string name) {
    E e;
    e.name = std::move(name);
    e.kind = EffectKind::Volume;
    styleSmoke(e);
    e.activation = Activation::Always;
    e.timing.fadeIn = 0.0;
    e.timing.fadeOut = 0.0;
    e.ground.mode = GroundGlow::Off;
    return e;
}

constexpr std::size_t kNameBytes = sizeof(MediumSource::grid);

glm::vec3 centreOf(const E& e) {
    return {storedOf(e, "centerX", 0.0f), storedOf(e, "centerY", 10.0f), storedOf(e, "centerZ", 0.0f)};
}
glm::vec3 sizeOf(const E& e) {
    return {std::max(storedOf(e, "sizeX", 20.0f), 1e-3f), std::max(storedOf(e, "sizeY", 20.0f), 1e-3f),
            std::max(storedOf(e, "sizeZ", 20.0f), 1e-3f)};
}

bool fill(const E& e, std::size_t, const EffectContext& ctx, const ResolvedAtmospheric& base,
          ResolvedAtmospheric& r) {
    r = base;
    r.anchor = centreOf(e);
    const EffectFlow flow = resolveEffectFlow(e, r.anchor, ctx);
    r.flow = flow.sample;
    r.flowInfluence = flow.influence;
    return true;
}

Result<void> validate(const E& e) {
    const std::string grid = e.values.getText("volume/grid");
    const std::string heat = e.values.getText("volume/temperatureGrid");
    if (grid.size() >= kNameBytes || heat.size() >= kNameBytes) {
        return fail("volume '{}': a grid name is at most {} characters", e.id, kNameBytes - 1);
    }
    return {};
}

void packMedium(const E& e, float envelope, const MediumFlowInput& flow, MediumSlot& out) {
    constexpr float kLeanFraction = 0.10f; // of the box's largest side, per unit influence, as the fog bank leans
    const glm::vec3 size = sizeOf(e);
    const glm::vec3 half = size * 0.5f;
    const glm::vec3 centre = centreOf(e) + flowLean(flow.sample, flow.influence) *
                                               (kLeanFraction * std::max({size.x, size.y, size.z}));
    const float boundRadius = std::sqrt(half.x * half.x + half.z * half.z);
    out.lane[0] = glm::vec4(centre, boundRadius);
    // Optical depth through the longest side at grid value 1 -> extinction per metre, so the authored number does not
    // change when the box is resized (the fog bank's rule, ADR-564).
    const float longest = std::max({size.x, size.y, size.z});
    out.lane[1] = glm::vec4(half, (std::max(storedOf(e, "density", 1.0f), 0.0f) / longest) * envelope);
    const glm::vec3 albedo = glm::max(e.values.getColor("volume/color", glm::vec3(0.78f, 0.78f, 0.80f)), glm::vec3(0.0f));
    out.lane[2] = glm::vec4(albedo, std::max(storedOf(e, "scatter", 1.0f), 0.0f));
    const glm::vec3 glowColour =
        glm::max(e.values.getColor("volume/emissionColor", glm::vec3(1.0f, 0.45f, 0.12f)), glm::vec3(0.0f));
    out.lane[3] = glm::vec4(glowColour * (std::max(storedOf(e, "emission", 0.0f), 0.0f) * envelope),
                            std::clamp(storedOf(e, "heat", 1.0f), 0.0f, 1.0f));
    out.lane[4] = glm::vec4(-1.0f, -1.0f, std::max(storedOf(e, "selfShadow", 0.0f), 0.0f), 0.0f);
    const float yaw = glm::radians(storedOf(e, "yaw", 0.0f));
    out.lane[5] = glm::vec4(std::cos(yaw), std::sin(yaw), 0.0f, 0.0f);
}

void copyName(char (&dst)[kNameBytes], const std::string& s) {
    std::memset(dst, 0, sizeof(dst));
    std::memcpy(dst, s.data(), std::min(s.size(), kNameBytes - 1));
}

void source(const E& e, MediumSource& out) {
    copyName(out.grid, e.values.getText("volume/grid"));
    copyName(out.temperature, e.values.getText("volume/temperatureGrid"));
}

// The two names are not parameters (a name is not a number a route can drive); they are written beside the rows.
void writeExtra(const E& e, nlohmann::json& block) {
    block["grid"] = e.values.getText("volume/grid");
    block["temperatureGrid"] = e.values.getText("volume/temperatureGrid");
}

Result<void> readExtra(E& e, const nlohmann::json& block) {
    for (const char* key : {"grid", "temperatureGrid"}) {
        if (!block.contains(key)) {
            continue;
        }
        if (!block.at(key).is_string()) {
            return fail("volume '{}': '{}' must be a name", e.id, key);
        }
        e.values.setText(std::string("volume/") + key, block.at(key).get<std::string>());
    }
    return {};
}

EffectSchema buildSchema() {
    EffectSchema s;
    s.kind = EffectKind::Volume;
    s.key = "volume";
    s.enumName = "Volume";
    s.displayName = "Volume";
    s.description = "A placed volume with its own colour: a box holding a density grid (a Houdini smoke or pyro, still or "
                    "moving) drawn with its own colour, glow and self-shadow, beside the scene's ordinary fog.";
    s.performance = PerformanceClass::High;
    s.primaryCost = CostFragment | CostExtraPass;
    s.addLabel = "Add volume";
    s.addTip = "A box holding a density grid from the scene: smoke, steam or a cloud with its own colour and glow,\n"
               "standing beside the ordinary fog. Name the grid in the Grid row.";
    s.fields = kFields;
    s.texts = kTexts;
    s.styles = kStyles;
    s.routes = kRoutes;
    s.beatLeaf = "emission";
    s.groundGlow = false;
    s.factory = make;
    s.resolve.bucket = EffectBucket::Medium;
    s.targets = targetBit(EffectTarget::World);
    s.category = EffectCategory::Atmosphere;
    s.stage = RenderStage::Volumetric;
    s.resolve.pack = packMedium;
    s.resolve.fill = fill;
    s.resolve.source = source;
    s.validate = validate;
    s.writeExtra = writeExtra;
    s.readExtra = readExtra;
    return s;
}

} // namespace

const EffectSchema& volumeSchema() {
    static const EffectSchema kSchema = buildSchema();
    return kSchema;
}

} // namespace avgen::world
