// ADR-3457: the model Painter is given holds the shape and its materials' names, and names no other file.

#include "ai/painter_mesh.hpp"

#include <catch2/catch_test_macros.hpp>

#include <set>

using namespace avgen;

TEST_CASE("The model Painter gets names no file but Studio's own, and its materials have plain names", "[ai][art][painter][adr3457]") {
    const std::string obj = "# made by /Users/someone\r\nmtllib ../../../secret/private.mtl\nmtllib /etc/x.mtl\n"
                            "o ../../up\nv 0 0 0\nv 1 0 0 0.5 0.5 0.5\n  v 0 1.5e-3 -0\nvt 0 0\nvt 1 0\nvt 0 1\nvn 0 0 1\n"
                            "usemtl ../../../../Desktop/out\ns 1\nf 1/1/1 2/2/1 \\\n 3/3/1\nusemtl Red Paint\nf 1 2 3\n"
                            "usemtl red_paint\nf 1//1 2//1 3//1\nusemtl Red Paint\nf -3 -2 -1\nusemtl \xC3\xA9\nf 1 2 3\n"
                            "map_Kd /etc/passwd\ncall other.obj\ncurv 0 1 1 2\n";
    const auto clean = ai::cleanPainterMesh(obj, "model.mtl");
    REQUIRE(clean);
    const std::string all = clean->obj + clean->materials;
    for (const char* gone : {"..", "secret", "/etc", "/Users", "map_", "call", "curv", "#", "\\", "\r"}) {
        INFO(gone);
        CHECK(all.find(gone) == std::string::npos);
    }
    CHECK(clean->obj.starts_with("mtllib model.mtl\n"));
    CHECK(clean->obj.find("mtllib", 7) == std::string::npos);
    REQUIRE(clean->names.size() == 4);
    CHECK(clean->names[1] == "Red_Paint");
    CHECK(clean->names[2] == "red_paint_2"); // letter case does not tell two files apart
    CHECK(clean->names[3] == "material");
    for (const std::string& n : clean->names) {
        CHECK(n.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == std::string::npos);
        CHECK(clean->materials.find("newmtl " + n + "\n") != std::string::npos);
    }
    // The shape is the same, face by face.
    CHECK(clean->obj.find("v 1 0 0 0.5 0.5 0.5\n") != std::string::npos);
    CHECK(clean->obj.find("v 0 1.5e-3 -0\n") != std::string::npos);
    CHECK(clean->obj.find("f -3 -2 -1\n") != std::string::npos);
    std::size_t faces = 0;
    for (std::size_t at = clean->obj.find("\nf "); at != std::string::npos; at = clean->obj.find("\nf ", at + 1)) {
        ++faces;
    }
    CHECK(faces == 5);
}

TEST_CASE("What is no readable OBJ is refused", "[ai][art][painter][adr3457]") {
    for (const char* bad : {"", "v 0 0 0\n", "v 0 0 /etc/passwd\nf 1 1 1\n", "v 0 0 0\nf 1 2 ../x\n", "Kaydara FBX Binary  ", "f\n"}) {
        INFO(bad);
        CHECK_FALSE(ai::cleanPainterMesh(bad, "model.mtl"));
    }
}
