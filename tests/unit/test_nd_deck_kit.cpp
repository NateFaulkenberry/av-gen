// A kit mesh whose two parts have a top face in the same plane over the same ground flickers when the camera
// moves: the depth test cannot tell the two apart, so the pixel is the deck's colour in one frame and the trim's
// in the next (the Neon Dreams pier, the right-hand edge of the deck as the camera passes).
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

namespace {

struct UpTriangle {
    std::size_t part;
    float y, x0, x1, z0, z1;
};

std::vector<UpTriangle> upFacingFlatTriangles(const std::filesystem::path& file) {
    std::ifstream in(file, std::ios::binary);
    std::vector<std::uint8_t> b((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    REQUIRE(b.size() > 28);
    std::uint32_t jsonLen = 0;
    std::memcpy(&jsonLen, b.data() + 12, 4);
    const auto j = nlohmann::json::parse(b.begin() + 20, b.begin() + 20 + jsonLen);
    const std::size_t bin = 20 + jsonLen + 8;
    auto accessorBytes = [&](int index, std::size_t& count, std::size_t& stride, std::size_t& offset) {
        const auto& a = j["accessors"][index];
        const auto& v = j["bufferViews"][a["bufferView"].get<int>()];
        count = a["count"].get<std::size_t>();
        offset = bin + v.value("byteOffset", 0) + a.value("byteOffset", 0);
        stride = v.value("byteStride", 0);
    };
    std::vector<UpTriangle> out;
    std::size_t part = 0;
    for (const auto& mesh : j["meshes"]) {
        for (const auto& prim : mesh["primitives"]) {
            ++part;
            if (!prim.contains("indices")) continue;
            std::size_t nv = 0, vs = 0, vo = 0, ni = 0, is = 0, io = 0;
            accessorBytes(prim["attributes"]["POSITION"].get<int>(), nv, vs, vo);
            accessorBytes(prim["indices"].get<int>(), ni, is, io);
            if (vs == 0) vs = 12;
            const bool wide = j["accessors"][prim["indices"].get<int>()]["componentType"].get<int>() == 5125;
            auto vertex = [&](std::uint32_t i) {
                float p[3];
                std::memcpy(p, b.data() + vo + i * vs, 12);
                return std::array<float, 3>{p[0], p[1], p[2]};
            };
            auto index = [&](std::size_t k) {
                if (wide) { std::uint32_t v; std::memcpy(&v, b.data() + io + k * 4, 4); return v; }
                std::uint16_t v; std::memcpy(&v, b.data() + io + k * 2, 2); return std::uint32_t(v);
            };
            for (std::size_t k = 0; k + 2 < ni; k += 3) {
                const auto a = vertex(index(k)), c = vertex(index(k + 1)), d = vertex(index(k + 2));
                if (std::fabs(a[1] - c[1]) > 1e-5f || std::fabs(a[1] - d[1]) > 1e-5f) continue;
                const float ny = (c[2] - a[2]) * (d[0] - a[0]) - (c[0] - a[0]) * (d[2] - a[2]);
                if (ny <= 0.0f) continue; // facing down
                out.push_back({part, a[1], std::min({a[0], c[0], d[0]}), std::max({a[0], c[0], d[0]}),
                               std::min({a[2], c[2], d[2]}), std::max({a[2], c[2], d[2]})});
            }
        }
    }
    return out;
}

std::size_t coplanarOverlaps(const std::vector<UpTriangle>& t) {
    std::size_t n = 0;
    for (std::size_t i = 0; i < t.size(); ++i) {
        for (std::size_t k = i + 1; k < t.size(); ++k) {
            if (t[i].part == t[k].part || std::fabs(t[i].y - t[k].y) > 1e-4f) continue;
            const float ox = std::min(t[i].x1, t[k].x1) - std::max(t[i].x0, t[k].x0);
            const float oz = std::min(t[i].z1, t[k].z1) - std::max(t[i].z0, t[k].z0);
            if (ox > 1e-3f && oz > 1e-3f) ++n;
        }
    }
    return n;
}

} // namespace

TEST_CASE("the Neon Dreams pier span has no two parts with a top face in one plane over the same ground") {
    const std::filesystem::path glb = std::filesystem::path(AVGEN_SOURCE_DIR) / "examples" / "neon-dreams" / "meshes" /
                                      "decks" / "pier_span_22m.glb";
    REQUIRE(std::filesystem::exists(glb));
    CHECK(coplanarOverlaps(upFacingFlatTriangles(glb)) == 0);
}
