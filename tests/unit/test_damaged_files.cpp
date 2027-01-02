// ADR-3524: a file that promises more than it holds gives the ordinary error, or what it does hold. It never decides how
// much memory is asked for, and no exception leaves a loader.

#include "analysis/stem_analysis.hpp"
#include "app/engine.hpp"
#include "assets/bvh_loader.hpp"
#include "assets/gltf_loader.hpp"
#include "audio/audio_file.hpp"
#include "scene/scene.hpp"
#include "support/gltf_fixture.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <new>
#include <string>
#include <utility>
#include <vector>

using namespace avgen;
namespace fs = std::filesystem;

namespace {

fs::path scratch(const std::string& name) {
    return testsupport::processTempDir() / ("damaged-" + name);
}

void write(const fs::path& path, const std::vector<std::uint8_t>& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    for (const std::uint8_t b : bytes) {
        out.put(static_cast<char>(b));
    }
    REQUIRE(out.good());
}

// An 'acid' chunk and a 'data' chunk whose length is about 800 million bytes, in 97 bytes. A fuzzer wrote it.
const std::vector<std::uint8_t> kShortWav{
    0x52, 0x49, 0x46, 0x46, 0x0c, 0x01, 0x00, 0x00, 0x57, 0x41, 0x56, 0x45, 0x66, 0x6d, 0x74, 0x20, 0x10, 0x00, 0x00, 0x00,
    0x02, 0x00, 0x01, 0x00, 0x80, 0xbb, 0x00, 0x00, 0x00, 0x77, 0x01, 0x00, 0x02, 0x00, 0x10, 0x00, 0x61, 0x63, 0x69, 0x64,
    0x18, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xf5, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00,
    0x04, 0x00, 0x04, 0x00, 0x00, 0x00, 0xf0, 0x42, 0x64, 0x61, 0x74, 0x61, 0xc8, 0x49, 0x44, 0x31, 0x03, 0x00, 0x00, 0x00,
    0x00, 0x00, 0xbb, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xbf, 0xff, 0xff, 0xff};

// 200 samples of 8 bits, in a file that says it has `claim`.
fs::path wavClaiming(std::uint32_t claim) {
    std::vector<std::uint8_t> b;
    const auto text = [&](const char* s) { b.insert(b.end(), s, s + 4); };
    const auto u32 = [&](std::uint32_t v) {
        for (int i = 0; i < 4; ++i) {
            b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
        }
    };
    text("RIFF");
    u32(claim > 0xffffff00u ? 0xffffffffu : claim + 36);
    text("WAVE");
    text("fmt ");
    u32(16);
    u32(0x00010001u); // PCM, one channel
    u32(48000);
    u32(48000);
    u32(0x00080001u); // one byte a frame, 8 bits
    text("data");
    u32(claim);
    for (int i = 0; i < 200; ++i) {
        b.push_back(static_cast<std::uint8_t>(i));
    }
    const fs::path path = scratch("claim-" + std::to_string(claim) + ".wav");
    write(path, b);
    return path;
}

std::string bvh(const std::string& channels, const std::string& frames) {
    return "HIERARCHY\nROOT hip\n{\nOFFSET 0 0 0\nCHANNELS " + channels +
           " Xposition Yposition Zposition\n}\nMOTION\nFrames: " + frames + "\nFrame Time: 0.1\n1 2 3\n4 5 6\n";
}

// The fixture's triangle with one piece of its JSON changed, the length kept so that the file stays a good GLB.
fs::path glbWith(const std::string& name, const std::string& from, std::string to) {
    const fs::path path = testsupport::writeTriangleGlb("damaged-" + name);
    std::ifstream in(path, std::ios::binary);
    std::string bytes((std::istreambuf_iterator<char>(in)), {});
    in.close();
    const auto at = bytes.find(from);
    REQUIRE(at != std::string::npos);
    REQUIRE(to.size() <= from.size());
    to.resize(from.size(), ' ');
    bytes.replace(at, from.size(), to);
    std::ofstream(path, std::ios::binary | std::ios::trunc) << bytes;
    return path;
}

} // namespace

TEST_CASE("A sound file that promises more than it holds is not believed", "[audio][damaged][adr3524]") {
    for (const std::uint32_t claim : {200u, 0x7ffffff0u, 0xfffffff0u}) {
        INFO("claims " << claim);
        Result<audio::AudioFile> file = fail("not read");
        REQUIRE_NOTHROW(file = audio::AudioFile::load(wavClaiming(claim)));
        if (file) {
            CHECK(file->frameCount() == 200);
        }
        std::uint64_t declared = 0;
        static_cast<void>(audio::AudioFile::decode(
            wavClaiming(claim), [&](const audio::DecodeFormat& f, std::span<const float>) { declared = f.declaredFrames; }));
        CHECK(declared <= 16u * 244u);
    }
    const auto whole = audio::AudioFile::load(wavClaiming(200));
    REQUIRE(whole.has_value());
    CHECK(whole->frameCount() == 200);
}

TEST_CASE("A damaged sound file does not stop the program", "[app][audio][damaged][adr3524]") {
    const fs::path bad = scratch("short.wav");
    write(bad, kShortWav);
    REQUIRE_NOTHROW(static_cast<void>(audio::AudioFile::load(bad)));
    audio::StemFileFacts facts;
    REQUIRE_NOTHROW(static_cast<void>(analysis::StemTrack::analyzeFile(bad, {}, facts)));

    app::Engine engine{app::EngineMode::Live};
    engine.useSilentOutputForTest();
    engine.setLiveControl(false);
    REQUIRE_NOTHROW(static_cast<void>(engine.loadAudio(bad)));

    // A project whose song was damaged after it was saved opens.
    const fs::path dir = scratch("project");
    fs::create_directories(dir);
    const fs::path song = dir / "song.wav";
    REQUIRE(audio::AudioFile::fromInterleaved(std::vector<float>(48000, 0.1f), 1, 48000).writeWav(song).has_value());
    REQUIRE(engine.loadAudio(song).has_value());
    REQUIRE(engine.saveProject(dir / "p.json").has_value());
    write(song, kShortWav);
    app::Engine again{app::EngineMode::Live};
    again.useSilentOutputForTest();
    again.setLiveControl(false);
    Result<void> opened;
    REQUIRE_NOTHROW(opened = again.loadProject(dir / "p.json"));
    CHECK(opened.has_value());
}

TEST_CASE("No memory for a sound file is an ordinary error", "[audio][damaged][adr3524]") {
    for (const bool length : {false, true}) {
        Result<audio::DecodeFormat> r = fail("not read");
        REQUIRE_NOTHROW(r = audio::AudioFile::decode(
                            wavClaiming(200), [&](const audio::DecodeFormat&, std::span<const float>) {
                                if (length) {
                                    throw std::length_error("vector");
                                }
                                throw std::bad_alloc();
                            }));
        REQUIRE_FALSE(r.has_value());
        CHECK(r.error().message.find("memory") != std::string::npos);
    }
}

TEST_CASE("A BVH file with an impossible count is refused", "[assets][bvh][damaged][adr3524]") {
    const auto good = assets::parseBvh(bvh("3", "2"), {});
    REQUIRE(good.has_value());
    CHECK(good->frames == 2);
    for (const char* count : {"nan", "inf", "-1", "1e30", "5000000000", "1e6"}) {
        INFO(count);
        const auto channels = assets::parseBvh(bvh(count, "2"), {});
        REQUIRE_FALSE(channels.has_value());
        CHECK(channels.error().message.find("impossible count") != std::string::npos);
        const auto frames = assets::parseBvh(bvh("3", count), {});
        REQUIRE_FALSE(frames.has_value());
        CHECK(frames.error().message.find("count") != std::string::npos);
    }
}

TEST_CASE("A glTF accessor that reaches past its bytes is read as empty", "[assets][gltf][damaged][adr3524]") {
    const auto load = [](const fs::path& path, scene::Scene& into) {
        Result<assets::GltfLoadSummary> r = fail("not read");
        REQUIRE_NOTHROW(r = assets::loadGltf(path, into));
        REQUIRE(r.has_value());
        return *r;
    };
    {
        scene::Scene scene;
        const auto r = load(testsupport::writeTriangleGlb("damaged-none"), scene);
        CHECK(r.meshes == 1);
        CHECK(r.warnings.empty());
    }
    struct Case {
        const char* name;
        const char* from;
        const char* to;
        std::size_t meshes;
    };
    for (const Case& c : {
             Case{"positions", R"("count":3,"type":"VEC3","min")", R"("count":4,"type":"VEC3","min")", 0},
             Case{"normals", R"("count":3,"type":"VEC3"})", R"("count":9,"type":"VEC3"})", 1}, // made again from the faces
             Case{"indices", R"("count":3,"type":"SCALAR")", R"("count":6,"type":"SCALAR")", 0},
             Case{"view", R"("byteOffset":36,"byteLength":36)", R"("byteOffset":36,"byteLength":99)", 1},
             // the positions with no bytes at all: ten million vertices of zeros
             Case{"nothing", R"({"bufferView":0,"componentType":5126,"count":3,)", R"({"componentType":5126,"count":9999999,)", 0},
         }) {
        INFO(c.name);
        scene::Scene scene;
        const auto r = load(glbWith(c.name, c.from, c.to), scene);
        CHECK(r.meshes == c.meshes);
        REQUIRE_FALSE(r.warnings.empty());
        CHECK(r.warnings.front().find("not in the file") != std::string::npos);
    }
    // No index list: the vertices in order, and only for vertices that are there.
    {
        scene::Scene scene;
        const auto r = load(glbWith("no-indices", R"(,"indices":2)", ""), scene);
        CHECK(r.meshes == 1);
        CHECK(r.warnings.empty());
    }
}

TEST_CASE("A glTF mesh with no index list asks for no more than its vertices", "[assets][gltf][damaged][adr3524]") {
    // The fixture without its index list, whose positions are said to be 4e18: nobody has the memory for a list of those.
    const fs::path path = testsupport::writeTriangleGlb("damaged-no-indices-many");
    std::ifstream in(path, std::ios::binary);
    std::string bytes((std::istreambuf_iterator<char>(in)), {});
    in.close();
    const std::size_t size = bytes.size();
    std::size_t end = 0;
    for (const auto& [from, to] : {std::pair<std::string, std::string>{R"(,"indices":2)", ""},
                                   {R"("count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0])", R"("count":4000000000000000000,"type":"VEC3")"}}) {
        const auto at = bytes.find(from);
        REQUIRE(at != std::string::npos);
        bytes.replace(at, from.size(), to);
        end = at + to.size();
    }
    REQUIRE(bytes.size() <= size);
    bytes.insert(end, size - bytes.size(), ' '); // the length kept, so that the file stays a good GLB
    std::ofstream(path, std::ios::binary | std::ios::trunc) << bytes;

    scene::Scene scene;
    Result<assets::GltfLoadSummary> r = fail("not read");
    REQUIRE_NOTHROW(r = assets::loadGltf(path, scene));
    REQUIRE(r.has_value());
    CHECK(r->meshes == 0);
    REQUIRE_FALSE(r->warnings.empty());
    CHECK(r->warnings.front().find("not in the file") != std::string::npos);
}
