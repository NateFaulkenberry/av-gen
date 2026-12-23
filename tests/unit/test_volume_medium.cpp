// The placed volume with its own colour (ADR-3176): a box holding a density grid, the fifth placed medium.
//
// What each case guards, and how it was seen to fail:
//   1. The kind is registered under the name "volume", and its two grid names are not parameters but survive the file
//      (the writer and reader are the kind's own). Seen red before the kind existed.
//   2. Its rows reach the packed lanes the march reads: colour, density (normalised by the longest side), glow, shadow.
//   3. Its bound contains every corner of the box, at any turn -- the claim the march clips to (ADR-566). Seen red by
//      dropping the yaw from the bound's radius.
//   4. It takes a slot beside the other media, and carries its grid names beside the slot; a name too long to carry is
//      refused rather than cut.
//   5. Colour, density and glow are parameters a route can drive; the two names are not.
//   6. The CPU path tracer does not represent placed media, and says so for a volume as it does for the fog: its report
//      names the volume's slot as drawn by the raster only (a hybrid render keeps it).
//   7. The card's name picker offers the scene's grid fields and refuses a name too long to carry.

#include "params/parameter_set.hpp"
#include "pathtrace/snapshot.hpp"
#include "scene/mesh_generators.hpp"
#include "scene/scene.hpp"
#include "spatial/field.hpp"
#include "ui/effects_panel_logic.hpp"
#include "world/atmospherics.hpp"
#include "world/effects/effect_params.hpp"
#include "world/effects/effect_registry.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cmath>
#include <string>

using Catch::Approx;
using namespace avgen;

namespace {

world::EffectInstance makeVolume() {
    world::EffectInstance e = world::makeEffect(world::EffectKind::Volume, "Plume");
    e.values.setFloat("volume/centerX", 4.0f);
    e.values.setFloat("volume/centerY", 12.0f);
    e.values.setFloat("volume/centerZ", -6.0f);
    e.values.setFloat("volume/sizeX", 10.0f);
    e.values.setFloat("volume/sizeY", 30.0f);
    e.values.setFloat("volume/sizeZ", 6.0f);
    e.values.setFloat("volume/density", 3.0f);
    e.values.setColor("volume/color", glm::vec3(0.1f, 0.8f, 0.2f));
    e.values.setFloat("volume/emission", 2.0f);
    e.values.setColor("volume/emissionColor", glm::vec3(1.0f, 0.5f, 0.0f));
    e.values.setFloat("volume/selfShadow", 1.5f);
    e.values.setText("volume/grid", "plumeDensity");
    e.values.setText("volume/temperatureGrid", "plumeHeat");
    return e;
}

world::MediumSlot packed(const world::EffectInstance& e, float envelope = 1.0f) {
    world::MediumSlot slot{};
    world::packMediumSlot(e, envelope, slot);
    return slot;
}

} // namespace

TEST_CASE("a volume is a registered kind whose grid names survive the file", "[volume][effects]") {
    CHECK(world::effectKindFromName("volume") == world::EffectKind::Volume);
    REQUIRE(world::effectSchema(world::EffectKind::Volume) != nullptr);
    CHECK(world::effectSchema(world::EffectKind::Volume)->resolve.bucket == world::EffectBucket::Medium);

    const world::EffectInstance original = makeVolume();
    const nlohmann::json written = original.toJson();
    CHECK(written["type"] == "volume");
    CHECK(written["parameters"]["grid"] == "plumeDensity");
    CHECK(written["parameters"]["temperatureGrid"] == "plumeHeat");

    const auto back = world::EffectInstance::fromJson(written);
    REQUIRE(back.has_value());
    CHECK(back->values.getText("volume/grid") == "plumeDensity");
    CHECK(back->values.getText("volume/temperatureGrid") == "plumeHeat");
    CHECK(back->values.getFloat("volume/sizeY", 0.0f) == Approx(30.0f));
    CHECK(back->values.getColor("volume/color", glm::vec3(0.0f)).g == Approx(0.8f));
    // And it writes the same file again: nothing is lost or invented on the way through.
    CHECK(back->toJson() == written);

    SECTION("a name that is not text is refused, not skipped") {
        nlohmann::json bad = written;
        bad["parameters"]["grid"] = 7;
        CHECK_FALSE(world::EffectInstance::fromJson(bad).has_value());
    }
}

TEST_CASE("a volume's rows reach the lanes the march reads", "[volume][effects]") {
    const world::MediumSlot slot = packed(makeVolume());
    CHECK(slot.kind == static_cast<std::uint32_t>(world::EffectKind::Volume));
    CHECK(slot.lane[15].x == Approx(48.0f));
    // centre, and the bound radius (half the horizontal diagonal) is the gate
    CHECK(slot.lane[0].x == Approx(4.0f));
    CHECK(slot.lane[0].y == Approx(12.0f));
    CHECK(slot.lane[0].z == Approx(-6.0f));
    CHECK(slot.lane[0].w == Approx(std::sqrt(25.0f + 9.0f)));
    // half extents; extinction = optical depth 3 over the longest side (30 m)
    CHECK(slot.lane[1].x == Approx(5.0f));
    CHECK(slot.lane[1].y == Approx(15.0f));
    CHECK(slot.lane[1].z == Approx(3.0f));
    CHECK(slot.lane[1].w == Approx(3.0f / 30.0f));
    // its own colour
    CHECK(slot.lane[2].x == Approx(0.1f));
    CHECK(slot.lane[2].y == Approx(0.8f));
    CHECK(slot.lane[2].z == Approx(0.2f));
    // glow = colour x strength
    CHECK(slot.lane[3].x == Approx(2.0f));
    CHECK(slot.lane[3].y == Approx(1.0f));
    CHECK(slot.lane[3].z == Approx(0.0f));
    // the renderer resolves the two slots; the packer leaves them at "none"
    CHECK(slot.lane[4].x == Approx(-1.0f));
    CHECK(slot.lane[4].y == Approx(-1.0f));
    CHECK(slot.lane[4].z == Approx(1.5f));

    SECTION("the lifecycle envelope thins the medium and leaves its colour alone") {
        const world::MediumSlot half = packed(makeVolume(), 0.5f);
        CHECK(half.lane[1].w == Approx(slot.lane[1].w * 0.5f));
        CHECK(half.lane[3].x == Approx(slot.lane[3].x * 0.5f));
        CHECK(half.lane[2].y == Approx(slot.lane[2].y));
    }
    SECTION("resizing the box does not change how thick it looks") {
        world::EffectInstance big = makeVolume();
        big.values.setFloat("volume/sizeX", 100.0f);
        big.values.setFloat("volume/sizeY", 300.0f);
        big.values.setFloat("volume/sizeZ", 60.0f);
        const world::MediumSlot b = packed(big);
        CHECK(b.lane[1].w * 300.0f == Approx(slot.lane[1].w * 30.0f));
    }
}

TEST_CASE("a volume's bound contains every corner of its box at any turn", "[volume][effects]") {
    for (const float yawDegrees : {0.0f, 30.0f, 45.0f, 90.0f, -135.0f}) {
        world::EffectInstance e = makeVolume();
        e.values.setFloat("volume/yaw", yawDegrees);
        const world::MediumSlot slot = packed(e);
        const world::MediumBound b = world::mediumBound(slot);
        REQUIRE(b.radiusXZ > 0.0f);
        const float yaw = glm::radians(yawDegrees);
        const glm::vec3 centre(slot.lane[0]);
        const glm::vec3 half(slot.lane[1]);
        for (const float sx : {-1.0f, 1.0f}) {
            for (const float sy : {-1.0f, 1.0f}) {
                for (const float sz : {-1.0f, 1.0f}) {
                    const glm::vec3 local(sx * half.x, sy * half.y, sz * half.z);
                    const glm::vec3 world(centre.x + std::cos(yaw) * local.x - std::sin(yaw) * local.z,
                                          centre.y + local.y,
                                          centre.z + std::sin(yaw) * local.x + std::cos(yaw) * local.z);
                    INFO("yaw " << yawDegrees);
                    CHECK(glm::length(glm::vec2(world.x - centre.x, world.z - centre.z)) <= b.radiusXZ);
                    CHECK(world.y >= b.yBot);
                    CHECK(world.y <= b.yTop);
                }
            }
        }
        // The shared reader: one bound for the cap too, so the union is the one cylinder.
        CHECK(b.capRadiusXZ == Approx(b.radiusXZ));
        CHECK(b.capYBot == Approx(b.yBot));
    }
}

TEST_CASE("a volume takes a medium slot beside the fog, with its grid names", "[volume][effects]") {
    std::vector<world::EffectInstance> effects;
    effects.push_back(world::makeEffect(world::EffectKind::VolumetricFog, "Mist"));
    effects.back().vortex.field.radius = 500.0f;
    effects.push_back(makeVolume());
    world::EffectInstance second = makeVolume();
    second.id = "plume2";
    second.values.setText("volume/grid", "otherDensity");
    second.values.setText("volume/temperatureGrid", "");
    effects.push_back(second);

    world::EffectContext ctx;
    world::AtmosphericFrame frame{};
    world::buildAtmosphericFrame(effects, ctx, frame);
    REQUIRE(frame.mediumCount == 3);
    CHECK(frame.mediaDropped == 0);
    // The fog is first, so slot 1 and 2 are the volumes, each with its own names.
    CHECK(frame.media[0].kind == static_cast<std::uint32_t>(world::EffectKind::VolumetricFog));
    CHECK(std::string(frame.mediaSource[0].grid).empty());
    CHECK(frame.media[1].kind == static_cast<std::uint32_t>(world::EffectKind::Volume));
    CHECK(std::string(frame.mediaSource[1].grid) == "plumeDensity");
    CHECK(std::string(frame.mediaSource[1].temperature) == "plumeHeat");
    CHECK(std::string(frame.mediaSource[2].grid) == "otherDensity");
    CHECK(std::string(frame.mediaSource[2].temperature).empty());

    SECTION("the slots are the cap: a fifth placed medium is counted as dropped, not drawn") {
        for (int i = 0; i < 3; ++i) {
            world::EffectInstance more = makeVolume();
            more.id = "more" + std::to_string(i);
            effects.push_back(more);
        }
        world::AtmosphericFrame full{};
        world::buildAtmosphericFrame(effects, ctx, full);
        CHECK(full.mediumCount == world::kMaxMedia);
        CHECK(full.mediaDropped >= 1);
    }
    SECTION("a name too long to carry is refused rather than cut") {
        world::EffectInstance e = makeVolume();
        e.values.setText("volume/grid", std::string(60, 'g'));
        CHECK_FALSE(e.validate().has_value());
    }
}

TEST_CASE("a route can drive a volume's colour, density and glow", "[volume][effects][params]") {
    params::ParameterSet params;
    std::vector<world::EffectInstance> effects{makeVolume()};
    world::EffectParameters registered = world::registerEffectParameters(params, effects);
    REQUIRE(registered.effects.size() == 1);
    const std::string id = effects[0].id;
    for (const char* leaf : {"color", "density", "emission", "emissionColor", "selfShadow", "scatter", "heat"}) {
        params::IParameter* p = params.find("fx/" + id + "/" + leaf);
        INFO(leaf);
        REQUIRE(p != nullptr);
        CHECK(p->flags().modulatable);
        CHECK(p->flags().serialized);
    }
    // a name is not a parameter
    CHECK(params.find("fx/" + id + "/grid") == nullptr);

    SECTION("a final colour reaches the packed lane, and a save keeps the base") {
        params::IParameter* colour = params.find("fx/" + id + "/color");
        REQUIRE(colour != nullptr);
        REQUIRE(colour->componentCount() == 3);
        colour->setFinalComponent(1, 0.2f); // as a route would, this frame
        world::applyEffectParameters(registered, effects);
        CHECK(packed(effects[0]).lane[2].y == Approx(0.2f));
        world::captureEffectParameters(registered, effects);
        CHECK(packed(effects[0]).lane[2].y == Approx(0.8f));
    }
    SECTION("the default routes name rows that exist") {
        const auto routes = world::defaultEffectRoutes(id, world::EffectKind::Volume);
        CHECK_FALSE(routes.empty());
        for (const auto& r : routes) {
            CHECK(params.find(r.target) != nullptr);
        }
    }
}

TEST_CASE("the card's name picker offers the scene's grids", "[volume][ui]") {
    spatial::FieldSet fields;
    spatial::FieldSpec grid;
    grid.name = "plumeDensity";
    grid.kind = spatial::FieldKind::Grid;
    grid.reference = "plume";
    fields.fields.push_back(grid);
    spatial::FieldSpec radial;
    radial.name = "falloff";
    radial.kind = spatial::FieldKind::Radial;
    fields.fields.push_back(radial);
    spatial::FieldSpec off = grid;
    off.name = "switchedOff";
    off.enabled = false;
    fields.fields.push_back(off);

    const std::vector<std::string> names = ui::gridFieldNames(fields);
    REQUIRE(names.size() == 1);
    CHECK(names[0] == "plumeDensity");

    world::EffectInstance e = makeVolume();
    const world::EffectSchema& schema = *world::effectSchema(world::EffectKind::Volume);
    REQUIRE(schema.texts.size() == 2);
    CHECK(ui::setEffectText(e, schema, schema.texts[0], "other"));
    CHECK(ui::effectTextValue(e, schema, schema.texts[0]) == "other");
    CHECK_FALSE(ui::setEffectText(e, schema, schema.texts[0], std::string(80, 'x')));
    CHECK(ui::effectTextValue(e, schema, schema.texts[0]) == "other");
}

TEST_CASE("the path tracer's report names a placed volume as drawn by the raster only", "[volume][pathtrace]") {
    scene::Scene s;
    s.addEntity("cube", s.addMesh(scene::makeCube(1.0f)));
    world::EffectInstance e = makeVolume();
    s.atmospherics.mediumCount = 1;
    world::packMediumSlot(e, 1.0f, s.atmospherics.media[0]);

    const pathtrace::Snapshot snap = pathtrace::buildSnapshot(s);
    const pathtrace::Capability* found = nullptr;
    for (const auto& c : snap.capabilities.entries) {
        if (c.feature == "atmospherics") {
            found = &c;
        }
    }
    REQUIRE(found != nullptr);
    CHECK(found->count == 1);
    CHECK(found->support != pathtrace::Support::Full);

    // A scene with no placed medium says nothing about atmospherics.
    scene::Scene plain;
    plain.addEntity("cube", plain.addMesh(scene::makeCube(1.0f)));
    for (const auto& c : pathtrace::buildSnapshot(plain).capabilities.entries) {
        CHECK(c.feature != "atmospherics");
    }
}

TEST_CASE("the hand-over block is drawn at second 0, and one without its timing is not", "[volume][effects]") {
    // What the Houdini helper writes into `.volume.json`, and what an agent puts in `effects`.
    nlohmann::json block = {{"id", "plume"},
                            {"type", "volume"},
                            {"name", "plume"},
                            {"owner", {{"kind", "world"}}},
                            {"timing", {{"fadeIn", 0.0}, {"fadeOut", 0.0}}},
                            {"parameters", {{"centerX", 0.0}, {"centerY", 5.0}, {"centerZ", 0.0}, {"sizeX", 8.0},
                                            {"sizeY", 8.0}, {"sizeZ", 8.0}, {"grid", "plumeDensity"}}}};
    const auto placed = world::EffectInstance::fromJson(block);
    REQUIRE(placed.has_value());
    world::EffectContext ctx;
    ctx.seconds = 0.0;
    std::vector<world::EffectInstance> list{*placed};
    world::AtmosphericFrame frame{};
    world::buildAtmosphericFrame(list, ctx, frame);
    CHECK(frame.mediumCount == 1);

    // The trap the block's timing avoids: every effect fades in over 0.35 s unless told otherwise, and a medium that is
    // fully faded out is not seated, so a still frame at second 0 would show nothing and say nothing.
    block.erase("timing");
    const auto faded = world::EffectInstance::fromJson(block);
    REQUIRE(faded.has_value());
    list = {*faded};
    world::AtmosphericFrame none{};
    world::buildAtmosphericFrame(list, ctx, none);
    CHECK(none.mediumCount == 0);
}
