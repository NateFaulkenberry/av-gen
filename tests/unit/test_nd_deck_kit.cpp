// A kit mesh whose two parts have a top face in the same plane over the same ground flickers when the camera
// moves: the depth test cannot tell the two apart, so the pixel is the deck's colour in one frame and the trim's
// in the next (the Neon Dreams pier, the right-hand edge of the deck as the camera passes).
#include "../support/generated_input.hpp"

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
    float y;
    std::array<std::array<float, 2>, 3> xz; // the footprint, as read (the winding is fixed when two are clipped)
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
                out.push_back({part, a[1], {{{a[0], a[2]}, {c[0], c[2]}, {d[0], d[2]}}}});
            }
        }
    }
    return out;
}

using Poly = std::vector<std::array<float, 2>>;

float signedArea(const Poly& p) {
    float s = 0.0f;
    for (std::size_t i = 0; i < p.size(); ++i) {
        const auto& a = p[i];
        const auto& b = p[(i + 1) % p.size()];
        s += a[0] * b[1] - b[0] * a[1];
    }
    return 0.5f * s;
}

Poly counterClockwise(Poly p) {
    if (signedArea(p) < 0.0f) std::reverse(p.begin(), p.end());
    return p;
}

// Sutherland-Hodgman: the part of convex `subject` inside convex `clip`.
Poly clipConvex(Poly subject, const Poly& clip) {
    for (std::size_t i = 0; i < clip.size() && !subject.empty(); ++i) {
        const auto& a = clip[i];
        const auto& b = clip[(i + 1) % clip.size()];
        auto side = [&](const std::array<float, 2>& p) { return (b[0] - a[0]) * (p[1] - a[1]) - (b[1] - a[1]) * (p[0] - a[0]); };
        Poly next;
        for (std::size_t j = 0; j < subject.size(); ++j) {
            const auto& p = subject[j];
            const auto& q = subject[(j + 1) % subject.size()];
            const float sp = side(p), sq = side(q);
            if (sp >= 0.0f) next.push_back(p);
            if ((sp >= 0.0f) != (sq >= 0.0f)) {
                const float t = sp / (sp - sq);
                next.push_back({p[0] + t * (q[0] - p[0]), p[1] + t * (q[1] - p[1])});
            }
        }
        subject = std::move(next);
    }
    return subject;
}

// ADR-2884: the number of pairs of up faces from two different parts, in one plane, whose footprints share more than
// `minArea` square metres. A box-against-box test counted every neighbouring pair of a curved ring (their bounding boxes
// touch); the area is what a depth fight needs. The seam slivers of a round deck are under 0.01 m2; the flickering ones
// are 0.3 m2 and up.
std::size_t coplanarOverlaps(std::vector<UpTriangle> t, float minArea = 0.05f) {
    std::sort(t.begin(), t.end(), [](const UpTriangle& a, const UpTriangle& b) { return a.y < b.y; });
    std::size_t n = 0;
    for (std::size_t i = 0; i < t.size(); ++i) {
        for (std::size_t k = i + 1; k < t.size() && t[k].y - t[i].y <= 1e-4f; ++k) {
            if (t[i].part == t[k].part) continue;
            const Poly a(t[i].xz.begin(), t[i].xz.end()), b(t[k].xz.begin(), t[k].xz.end());
            const Poly c = clipConvex(counterClockwise(a), counterClockwise(b));
            if (c.size() >= 3 && signedArea(c) > minArea) ++n;
        }
    }
    return n;
}

} // namespace

TEST_CASE("no Neon Dreams kit mesh has two parts with a top face in one plane over the same ground",
          "[nd][kit][adr2830][adr2884]") {
    AVGEN_REQUIRE_NEON_DREAMS_DIR();
    const std::filesystem::path root = avgen::testsupport::neonDreamsDir() / "meshes";
    REQUIRE(std::filesystem::exists(root / "decks" / "pier_span_22m.glb"));
    std::size_t scanned = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
        if (entry.path().extension() != ".glb") continue;
        ++scanned;
        INFO(std::filesystem::relative(entry.path(), root).string());
        CHECK(coplanarOverlaps(upFacingFlatTriangles(entry.path())) == 0);
    }
    CHECK(scanned > 100);
}
