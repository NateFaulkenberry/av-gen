// ADR-3365: the rules the prepass and the colour pass share. What they do to a picture is
// tests/rendering/test_prepass_faces_gpu.cpp.

#include "pathtrace/path_tracer.hpp"
#include "pathtrace/snapshot.hpp"
#include "rendering/face_culling.hpp"
#include "scene/mesh_generators.hpp"
#include "scene/scene.hpp"

#include <catch2/catch_test_macros.hpp>

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include <vector>

using namespace avgen;

TEST_CASE("Back faces are left out of a single-sided opaque surface and of nothing else", "[unit][face-culling]") {
    scene::Material m;
    CHECK(rendering::cullsBackFaces(m, false));
    CHECK_FALSE(rendering::cullsBackFaces(m, true)); // an effect's holes show the inside
    m.alphaMode = scene::AlphaMode::Mask;
    CHECK(rendering::cullsBackFaces(m, false));
    m.doubleSided = true;
    CHECK_FALSE(rendering::cullsBackFaces(m, false));

    scene::Material blended;
    blended.alphaMode = scene::AlphaMode::Blend;
    CHECK_FALSE(rendering::cullsBackFaces(blended, false));
    CHECK(rendering::cullsBackFaces(blended, false, true)); // glass that refracts is drawn as opaque glass
    blended.doubleSided = true;
    CHECK_FALSE(rendering::cullsBackFaces(blended, false, true));
}

TEST_CASE("A mirrored winding turns every triangle over and keeps its corners", "[unit][face-culling]") {
    CHECK(rendering::mirrors(glm::scale(glm::mat4(1.0f), glm::vec3(-1.0f, 1.0f, 1.0f))));
    CHECK_FALSE(rendering::mirrors(glm::scale(glm::mat4(1.0f), glm::vec3(-1.0f, -2.0f, 1.0f))));
    CHECK(rendering::mirrors(glm::scale(glm::mat4(1.0f), glm::vec3(-0.001f))));
    CHECK_FALSE(rendering::mirrors(glm::mat4(1.0f)));

    const std::vector<std::uint32_t> in{0, 1, 2, 2, 1, 3};
    CHECK(rendering::mirroredWinding(in) == std::vector<std::uint32_t>{0, 2, 1, 2, 3, 1});
    CHECK(rendering::mirroredWinding(rendering::mirroredWinding(in)) == in);
    CHECK(rendering::mirroredWinding({}).empty());
}

TEST_CASE("A traced camera ray sees the outside of a mirrored single-sided surface", "[unit][face-culling][pathtrace]") {
    // A green card before a red wall, its front to the camera. Mirrored across x it still faces the camera.
    pathtrace::TraceSettings t;
    t.width = 8;
    t.height = 8;
    t.samplesPerPixel = 4;
    t.maxDepth = 1;
    for (const bool mirrored : {false, true}) {
        for (const bool facing : {true, false}) {
            INFO("mirrored " << mirrored << ", facing the camera " << facing);
            scene::Scene s;
            s.environment.sky.enabled = false;
            s.environment.backgroundColor = glm::vec3(0.0f);
            scene::Entity& wall = s.addEntity("wall", s.addMesh(scene::makeQuad(5.0f)));
            wall.transform.position = glm::vec3(0.0f, 0.0f, -3.0f);
            wall.material.unlit = true;
            wall.material.baseColor = glm::vec3(1.0f, 0.0f, 0.0f);
            scene::Entity& card = s.addEntity("card", s.addMesh(scene::makeQuad(1.0f)));
            card.transform.scale.x = mirrored ? -1.0f : 1.0f;
            if (!facing) {
                card.transform.rotation = glm::angleAxis(3.14159265f, glm::vec3(0.0f, 1.0f, 0.0f));
            }
            card.material.unlit = true;
            card.material.baseColor = glm::vec3(0.0f, 1.0f, 0.0f);
            s.camera.position = glm::vec3(0.0f, 0.0f, 4.0f);
            s.camera.target = glm::vec3(0.0f);
            s.camera.lens.useExplicitFov = true;
            s.camera.fovYRadians = 0.3f;
            pathtrace::PathTracer tracer;
            pathtrace::Framebuffer fb;
            REQUIRE(tracer.render(pathtrace::buildSnapshot(s), t, fb).has_value());
            const glm::vec3 centre = fb.pixel(4, 4);
            CHECK((centre.y > 0.5f) == facing);
            CHECK((centre.x > 0.5f) == !facing);
        }
    }
}
