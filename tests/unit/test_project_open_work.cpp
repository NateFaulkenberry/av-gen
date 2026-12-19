// Step 1 of the project-loading programme (ADR-3065..3070): the work an open repeated, done once -- and the answer
// the same as the work done every time.

#include "analysis/analysis_track.hpp"
#include "assets/asset_registry.hpp"
#include "assets/gltf_loader.hpp"
#include "assets/image.hpp"
#include "assets/image_decode_cache.hpp"
#include "audio/audio_file.hpp"
#include "core/json_file.hpp"
#include "scene/animation.hpp"
#include "scene/clip_semantics.hpp"
#include "sonic/timbre.hpp"
#include "support/synth.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace avgen;
namespace fs = std::filesystem;

namespace {

fs::path scratchDir(const char* name) {
    const fs::path dir = testsupport::processTempDir() / name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    return dir;
}

void writeText(const fs::path& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary);
    out << text;
}

// A 4x4 picture whose pixels say which one it is.
void writePicture(const fs::path& path, std::uint8_t seed) {
    std::vector<std::uint8_t> rgba(4 * 4 * 4);
    for (std::size_t i = 0; i < rgba.size(); ++i) {
        rgba[i] = static_cast<std::uint8_t>(seed * 31 + i * 7);
    }
    REQUIRE(assets::writePng(path, 4, 4, rgba).has_value());
}

// One textured triangle whose base colour is `image`, as a .gltf beside its own .bin.
void writeTexturedGltf(const fs::path& gltf, const std::string& image) {
    const float data[] = {0, 0, 0, 1, 0, 0, 0, 1, 0, /* uv */ 0, 0, 1, 0, 0, 1};
    const fs::path bin = fs::path(gltf).replace_extension(".bin");
    {
        std::ofstream out(bin, std::ios::binary);
        out.write(reinterpret_cast<const char*>(data), sizeof(data));
    }
    writeText(gltf, R"({"asset":{"version":"2.0"},"scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0,"name":"tri"}],
"meshes":[{"primitives":[{"attributes":{"POSITION":0,"TEXCOORD_0":1},"material":0}]}],
"materials":[{"pbrMetallicRoughness":{"baseColorTexture":{"index":0}}}],
"textures":[{"source":0}],"images":[{"uri":")" + image + R"("}],
"buffers":[{"uri":")" + bin.filename().string() + R"(","byteLength":60}],
"bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":36},{"buffer":0,"byteOffset":36,"byteLength":24}],
"accessors":[{"bufferView":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]},
{"bufferView":1,"componentType":5126,"count":3,"type":"VEC2"}]})");
}

const scene::TextureData& onlyTexture(const scene::Scene& s) {
    REQUIRE(s.textures.size() == 1);
    return s.textures.front();
}

scene::Skeleton legs() {
    scene::Skeleton sk;
    sk.name = "legs";
    scene::Transform hips;
    hips.position = {0.0f, 1.0f, 0.0f};
    scene::Transform left;
    left.position = {-0.1f, -0.9f, 0.0f};
    scene::Transform right;
    right.position = {0.1f, -0.9f, 0.0f};
    sk.joints.push_back(scene::Joint{"root", -1, scene::Transform{}});
    sk.joints.push_back(scene::Joint{"hips", 0, hips});
    sk.joints.push_back(scene::Joint{"foot.l", 1, left});
    sk.joints.push_back(scene::Joint{"foot.r", 1, right});
    sk.palette = {0, 1, 2, 3};
    sk.inverseBind.assign(4, glm::mat4(1.0f));
    return sk;
}

// A hop of its own height and timing per index, so no two clips measure alike.
scene::AnimationClip hop(int n) {
    scene::AnimationClip clip;
    clip.name = "rig|Hop" + std::to_string(n);
    scene::AnimationChannel c;
    c.joint = 1;
    c.path = scene::AnimationPath::Translation;
    const float height = 0.1f + 0.05f * static_cast<float>(n % 7);
    const float centre = 0.35f + 0.02f * static_cast<float>(n % 11);
    for (int i = 0; i <= 60; ++i) {
        const float t = static_cast<float>(i) / 60.0f;
        float y = 1.0f;
        if (t > centre - 0.2f && t < centre + 0.2f) {
            const float u = (t - centre) / 0.2f;
            y += height * (1.0f - u * u);
        }
        c.times.push_back(t);
        c.values.emplace_back(0.0f, y, 0.0f, 0.0f);
    }
    clip.duration = 1.0f;
    clip.channels = {std::move(c)};
    return clip;
}

bool sameBits(float a, float b) { return std::memcmp(&a, &b, sizeof(float)) == 0; }

bool sameFeatures(const sonic::TimbreFeatures& a, const sonic::TimbreFeatures& b) {
    return a.silent == b.silent && sameBits(a.loudnessDb, b.loudnessDb) && sameBits(a.centroidHz, b.centroidHz) &&
           sameBits(a.bandwidthHz, b.bandwidthHz) && sameBits(a.rolloffHz, b.rolloffHz) &&
           sameBits(a.flatness, b.flatness) && sameBits(a.lowRatioDb, b.lowRatioDb) &&
           sameBits(a.highRatioDb, b.highRatioDb) && sameBits(a.relativeFlux, b.relativeFlux) &&
           sameBits(a.f0Hz, b.f0Hz) && sameBits(a.pitchConfidence, b.pitchConfidence) &&
           sameBits(a.harmonicity, b.harmonicity) && sameBits(a.inharmonicity, b.inharmonicity) &&
           sameBits(a.tonalness, b.tonalness) && sameBits(a.dissonance, b.dissonance) &&
           sameBits(a.peakCount, b.peakCount) && a.f0Count == b.f0Count && sameBits(a.width, b.width) &&
           a.stereo == b.stereo;
}

} // namespace

TEST_CASE("glTF files that name one picture decode it once, and get the pixels a fresh decode gives",
          "[adr3065][assets][registry]") {
    const fs::path dir = scratchDir("adr3065");
    writePicture(dir / "shared.png", 1);
    writePicture(dir / "copy.png", 1);  // the same bytes under another name
    writePicture(dir / "other.png", 2); // other bytes
    writeTexturedGltf(dir / "a.gltf", "shared.png");
    writeTexturedGltf(dir / "b.gltf", "shared.png");
    writeTexturedGltf(dir / "c.gltf", "copy.png");
    writeTexturedGltf(dir / "d.gltf", "other.png");

    scene::Scene fresh;
    REQUIRE(assets::loadGltf(dir / "a.gltf", fresh).has_value());
    const scene::TextureData& expected = onlyTexture(fresh);
    REQUIRE(expected.valid());

    assets::AssetRegistry registry(dir);
    registry.beginUse();
    for (const char* name : {"a.gltf", "b.gltf", "c.gltf"}) {
        auto loaded = registry.loadScene(name);
        REQUIRE(loaded.has_value());
        const scene::TextureData& got = onlyTexture((*loaded)->scene);
        CHECK(got.data == expected.data);
        CHECK(got.width == expected.width);
        CHECK(got.height == expected.height);
        CHECK(got.format == expected.format);
    }
    // c.gltf names copy.png: its texture is that file's (ADR-2110 shares by path, not by content).
    CHECK(onlyTexture((*registry.loadScene("c.gltf"))->scene).source ==
          fs::weakly_canonical(dir / "copy.png").string());
    CHECK(registry.decodedImages().decodes() == 1);
    CHECK(registry.decodedImages().hits() == 2);

    auto other = registry.loadScene("d.gltf");
    REQUIRE(other.has_value());
    CHECK(onlyTexture((*other)->scene).data != expected.data);
    CHECK(registry.decodedImages().decodes() == 2);

    // The load is over: the decoded pixels are not held past it.
    registry.releaseUnused();
    CHECK(registry.decodedImages().size() == 0);
}

TEST_CASE("an image decode cache keys on the bytes, so an edited file is decoded again", "[adr3065][assets]") {
    const fs::path dir = scratchDir("adr3065-edit");
    const fs::path png = dir / "p.png";
    writePicture(png, 3);
    assets::ImageDecodeCache cache;
    const auto decode = [&] { return assets::loadImage(png, true); };
    auto first = cache.fromFile(png, true, decode);
    REQUIRE(first.has_value());
    CHECK(cache.fromFile(png, true, decode)->data == first->data);
    CHECK(cache.decodes() == 1);
    CHECK(cache.hits() == 1);
    // Linear is another decode (another texture format).
    REQUIRE(cache.fromFile(png, false, [&] { return assets::loadImage(png, false); }).has_value());
    CHECK(cache.decodes() == 2);

    writePicture(png, 4);
    fs::last_write_time(png, fs::last_write_time(png) + std::chrono::seconds(2));
    auto edited = cache.fromFile(png, true, decode);
    REQUIRE(edited.has_value());
    CHECK(edited->data == assets::loadImage(png, true)->data);
    CHECK(edited->data != first->data);
    CHECK(cache.decodes() == 3);

    // A failed decode is not kept: the next asker tries again.
    int calls = 0;
    const auto failing = [&]() -> Result<scene::TextureData> {
        ++calls;
        return fail("no");
    };
    const std::vector<std::uint8_t> bytes{1, 2, 3};
    CHECK_FALSE(cache.fromBytes(bytes, true, failing).has_value());
    CHECK_FALSE(cache.fromBytes(bytes, true, failing).has_value());
    CHECK(calls == 2);
}

TEST_CASE("a rig's copies share its clips until one changes its own", "[adr3066][animation]") {
    scene::SkinnedRig rig;
    rig.skeleton = legs();
    rig.clips.push_back(hop(0));
    rig.clips.push_back(hop(1));

    scene::SkinnedRig copy = rig;
    CHECK(copy.clips.sharesWith(rig.clips));
    CHECK(copy.clips.size() == 2);
    CHECK(&copy.clips[0] == &rig.clips[0]); // the same keyframes, not equal ones

    copy.clips.push_back(hop(2));
    CHECK_FALSE(copy.clips.sharesWith(rig.clips));
    CHECK(rig.clips.size() == 2);
    CHECK(copy.clips.size() == 3);
    CHECK(copy.clips[1].name == rig.clips[1].name);

    scene::SkinnedRig other = rig;
    other.clips.mutate()[0].name = "renamed";
    CHECK(rig.clips[0].name == "rig|Hop0");
    CHECK(other.clips[0].name == "renamed");

    scene::SkinnedRig cleared = rig;
    cleared.clips.clear();
    CHECK(cleared.clips.empty());
    CHECK(rig.clips.size() == 2);
}

TEST_CASE("clip semantics measured together are each clip's own, in clip order", "[adr3067][motion][semantics]") {
    const scene::Skeleton sk = legs();
    std::vector<scene::AnimationClip> clips;
    for (int n = 0; n < 23; ++n) {
        clips.push_back(hop(n));
    }
    const scene::ClipSemanticsTable together = scene::clipSemantics(sk, clips);
    REQUIRE(together.clips.size() == clips.size());
    for (std::size_t i = 0; i < clips.size(); ++i) {
        const scene::ClipSemanticsTable alone = scene::clipSemantics(sk, {clips[i]});
        REQUIRE(alone.clips.size() == 1);
        scene::ClipSemanticsTable one = together;
        one.clips = {together.clips[i]};
        INFO("clip " << i);
        CHECK(scene::clipSemanticsJson(one).dump() == scene::clipSemanticsJson(alone).dump());
    }
}

TEST_CASE("a project file is parsed once per open and never answers for an edited file", "[adr3068][json]") {
    const fs::path dir = scratchDir("adr3068");
    const fs::path file = dir / "p.json";
    forgetJsonFile();
    writeText(file, R"({"format":"avgen-project","n":1})");
    const auto first = readJsonFile(file);
    REQUIRE(first != nullptr);
    CHECK((*first)["n"] == 1);
    CHECK(readJsonFile(file) == first); // the same document, not a second parse
    CHECK(jsonFileHeld());

    writeText(file, R"({"format":"avgen-project","n":2})"); // same size, other bytes
    const auto edited = readJsonFile(file);
    CHECK(edited != first);
    CHECK((*edited)["n"] == 2);

    // The load takes it, and nothing is kept after.
    const nlohmann::json taken = takeJsonFile(file);
    CHECK(taken["n"] == 2);
    CHECK_FALSE(jsonFileHeld());

    writeText(file, "{ not json");
    CHECK(readJsonFile(file)->is_discarded());
    CHECK(takeJsonFile(dir / "missing.json").is_discarded());
    forgetJsonFile();
    CHECK_FALSE(jsonFileHeld());
}

TEST_CASE("timbre analysed on workers is the serial pass to the bit", "[adr3069][sonic][timbre]") {
    constexpr std::uint32_t kRate = 48000;
    std::vector<float> mono = testsupport::sine(220.0f, kRate, kRate * 14);
    const std::vector<float> noise = testsupport::whiteNoise(kRate * 14, 0.3f, 7);
    for (std::size_t i = 0; i < mono.size(); ++i) {
        mono[i] = (i / (kRate / 2)) % 2 == 0 ? mono[i] : noise[i];
    }
    const auto file = audio::AudioFile::fromInterleaved(mono, 1, kRate);
    const auto track = analysis::AnalysisTrack::analyze(file, analysis::AnalyzerConfig{});
    REQUIRE(track.frames().size() >= 4 * 256); // enough for four workers or more

    const std::vector<sonic::TimbreFeatures> parallel = sonic::analyzeTimbre(track);
    sonic::TimbreAnalyzer serial(track.config().sampleRate, track.config().windowSize);
    REQUIRE(parallel.size() == track.frames().size());
    std::size_t differ = 0;
    for (std::size_t i = 0; i < track.frames().size(); ++i) {
        if (!sameFeatures(parallel[i], serial.analyze(track.frames()[i]))) {
            ++differ;
        }
    }
    CHECK(differ == 0);
}
