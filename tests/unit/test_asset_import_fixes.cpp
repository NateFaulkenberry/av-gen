// ADR-2396: asset.import keeps a .gltf's layout and never lets two imports share a sidecar; a texture or an
// environment that does not decode is refused; the audio formats the engine cannot decode are not offered.
// Every file is generated here: nothing is read from assets/.

#include "ai/tool_api.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "assets/image.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>
#include <vector>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("avgen_importfix_" + name + "_" + std::to_string(getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    return fs::weakly_canonical(dir);
}

std::string code(const api::CallResult& r) {
    if (r.error) {
        UNSCOPED_INFO(r.error->message);
    }
    return r.error ? ai::toolErrorCodeName(r.error->code) : "none";
}

std::string slurp(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void put(const fs::path& file, const std::string& bytes) {
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << bytes;
}

// One right triangle of side `size`, 36 bytes of positions in `bufferUri`, and, when `imageUri` is set, a base colour
// texture from it. `texture` is a real 2x2 PNG written beside the glTF's URI.
void writeGltf(const fs::path& gltf, const std::string& bufferUri, const std::string& imageUri, float size) {
    const float positions[9] = {0, 0, 0, size, 0, 0, 0, size, 0};
    std::string bin(reinterpret_cast<const char*>(positions), sizeof positions);
    put(gltf.parent_path() / bufferUri, bin);
    json doc = {{"asset", {{"version", "2.0"}}},
                {"scene", 0},
                {"scenes", json::array({{{"nodes", {0}}}})},
                {"nodes", json::array({{{"mesh", 0}, {"name", "tri"}}})},
                {"meshes", json::array({{{"primitives", json::array({{{"attributes", {{"POSITION", 0}}}, {"material", 0}}})}}})},
                {"buffers", json::array({{{"byteLength", 36}, {"uri", bufferUri}}})},
                {"bufferViews", json::array({{{"buffer", 0}, {"byteOffset", 0}, {"byteLength", 36}}})},
                {"accessors", json::array({{{"bufferView", 0}, {"componentType", 5126}, {"count", 3}, {"type", "VEC3"},
                                            {"min", {0, 0, 0}}, {"max", {size, size, 0}}}})}};
    json material = {{"pbrMetallicRoughness", {{"baseColorFactor", {1, 1, 1, 1}}}}};
    if (!imageUri.empty()) {
        const std::vector<std::uint8_t> rgba(2 * 2 * 4, 200);
        const auto png = assets::encodePng(2, 2, rgba);
        REQUIRE(png.has_value());
        put(gltf.parent_path() / imageUri, std::string(png->begin(), png->end()));
        doc["images"] = json::array({{{"uri", imageUri}}});
        doc["textures"] = json::array({{{"source", 0}}});
        material["pbrMetallicRoughness"]["baseColorTexture"] = {{"index", 0}};
    }
    doc["materials"] = json::array({material});
    put(gltf, doc.dump());
}

struct Rig {
    fs::path root;
    fs::path read;
    fs::path write;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;
    fs::path project;
    explicit Rig(const std::string& name) : root(freshDir(name)), read(root / "exports"), write(root / "work") {
        fs::create_directories(read);
        fs::create_directories(write);
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        o.permissions.readRoots = {read};
        o.permissions.writeRoots = {write};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
        const auto r = s->call("project.create", json{{"path", "p/"}, {"scene", "empty"}});
        REQUIRE(r.success);
        project = fs::path(r.result.at("folder").get<std::string>());
    }
    ~Rig() {
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    api::CallResult import(const fs::path& file, const json& extra = json::object()) {
        json args = extra;
        args["file"] = file.string();
        return s->call("asset.import", args);
    }
    fs::path models() const { return project / "assets" / "models"; }
    // Every regular file under assets/ with its bytes: a snapshot to compare a failed import against.
    std::vector<std::pair<std::string, std::string>> snapshot() const {
        std::vector<std::pair<std::string, std::string>> out;
        for (const auto& e : fs::recursive_directory_iterator(project / "assets")) {
            if (e.is_regular_file()) out.emplace_back(e.path().string(), slurp(e.path()));
        }
        std::sort(out.begin(), out.end());
        return out;
    }
};

} // namespace

TEST_CASE("a .gltf whose buffer and texture sit in subfolders imports with both", "[api][assets][adr2396]") {
    Rig rig("sub");
    SECTION("buffer in bin/, texture in tex/") {
        writeGltf(rig.read / "sub.gltf", "bin/tri.bin", "tex/a.png", 1.0f);
        const auto r = rig.import(rig.read / "sub.gltf");
        INFO(code(r));
        REQUIRE(r.success);
        CHECK(r.result.at("id") == "asset://project/models/sub/sub.gltf");
        CHECK(r.result.at("import").at("textures") == 1);
        CHECK(r.result.at("import").at("warnings").empty());
        CHECK(fs::exists(rig.models() / "sub" / "bin" / "tri.bin"));
        CHECK(fs::exists(rig.models() / "sub" / "tex" / "a.png"));
        CHECK(r.result.at("copied").size() == 3);
    }
    SECTION("buffer beside it, texture in tex/ (it used to import with the texture dropped)") {
        writeGltf(rig.read / "flatbuf.gltf", "tri.bin", "tex/a.png", 1.0f);
        const auto r = rig.import(rig.read / "flatbuf.gltf");
        INFO(code(r));
        REQUIRE(r.success);
        CHECK(r.result.at("import").at("textures") == 1);
        CHECK(r.result.at("import").at("warnings").empty());
    }
    SECTION("a percent-encoded name is copied under the name the loader looks for") {
        writeGltf(rig.read / "spaced.gltf", "my%20tri.bin", "", 1.0f);
        fs::rename(rig.read / "my%20tri.bin", rig.read / "my tri.bin");
        const auto r = rig.import(rig.read / "spaced.gltf");
        INFO(code(r));
        REQUIRE(r.success);
        CHECK(fs::exists(rig.models() / "spaced" / "my tri.bin"));
    }
}

TEST_CASE("two .gltf files sharing sidecar names never overwrite each other", "[api][assets][adr2396]") {
    Rig rig("clobber");
    writeGltf(rig.read / "one" / "flat.gltf", "tri.bin", "b.png", 1.0f);
    writeGltf(rig.read / "two" / "big.gltf", "tri.bin", "b.png", 10.0f);
    const auto first = rig.import(rig.read / "one" / "flat.gltf");
    REQUIRE(first.success);
    const std::string flatBin = slurp(rig.models() / "flat" / "tri.bin");
    const auto second = rig.import(rig.read / "two" / "big.gltf");
    INFO(code(second));
    REQUIRE(second.success);
    // the earlier asset is untouched, and its own summary is still true of it
    CHECK(slurp(rig.models() / "flat" / "tri.bin") == flatBin);
    CHECK(slurp(rig.models() / "big" / "tri.bin") != flatBin);
    const auto got = rig.s->call("asset.get", json{{"id", "asset://project/models/flat/flat.gltf"}});
    REQUIRE(got.success);
    CHECK(got.result.at("manifest").at("import").at("bounds").at("max")[0].get<double>() == Catch::Approx(1.0));
    const auto big = rig.s->call("asset.get", json{{"id", "asset://project/models/big/big.gltf"}});
    REQUIRE(big.success);
    CHECK(big.result.at("manifest").at("import").at("bounds").at("max")[0].get<double>() == Catch::Approx(10.0));
}

TEST_CASE("a different .gltf of the same name is refused, or versioned into its own folder", "[api][assets][adr2396]") {
    Rig rig("version");
    writeGltf(rig.read / "one" / "a.gltf", "tri.bin", "", 1.0f);
    writeGltf(rig.read / "two" / "a.gltf", "tri.bin", "", 3.0f);
    REQUIRE(rig.import(rig.read / "one" / "a.gltf").success);
    const auto before = rig.snapshot();
    CHECK(code(rig.import(rig.read / "two" / "a.gltf")) == "CONFLICT");
    CHECK(rig.snapshot() == before);
    const auto v = rig.import(rig.read / "two" / "a.gltf", json{{"ifExists", "version"}});
    INFO(code(v));
    REQUIRE(v.success);
    CHECK(v.result.at("id") == "asset://project/models/a-2/a.gltf");
    CHECK(v.result.at("versionOf") == "asset://project/models/a/a.gltf");
    // importing the first again is a duplicate, not a third copy
    const auto again = rig.import(rig.read / "one" / "a.gltf");
    REQUIRE(again.success);
    CHECK(again.result.at("duplicate") == true);
    CHECK(again.result.at("id") == "asset://project/models/a/a.gltf");
}

TEST_CASE("the same .gltf bytes over different sidecars is a different asset", "[api][assets][adr2396]") {
    Rig rig("sidecars");
    writeGltf(rig.read / "one" / "m.gltf", "tri.bin", "", 1.0f);
    writeGltf(rig.read / "two" / "m.gltf", "tri.bin", "", 1.0f);
    REQUIRE(slurp(rig.read / "one" / "m.gltf") == slurp(rig.read / "two" / "m.gltf"));
    put(rig.read / "two" / "tri.bin", std::string(36, '\0')); // same URI, other geometry
    REQUIRE(rig.import(rig.read / "one" / "m.gltf").success);
    const auto second = rig.import(rig.read / "two" / "m.gltf", json{{"ifExists", "version"}});
    INFO(code(second));
    REQUIRE(second.success);
    CHECK(second.result.at("duplicate") == false);
}

TEST_CASE("a .gltf that reaches outside its folder is refused and leaves nothing", "[api][assets][adr2396]") {
    Rig rig("escape");
    writeGltf(rig.read / "inner" / "x.gltf", "tri.bin", "", 1.0f);
    json doc = json::parse(slurp(rig.read / "inner" / "x.gltf"));
    doc["buffers"][0]["uri"] = "../outside.bin";
    put(rig.read / "inner" / "x.gltf", doc.dump());
    put(rig.read / "outside.bin", std::string(36, '\0'));
    const auto before = rig.snapshot();
    const auto r = rig.import(rig.read / "inner" / "x.gltf");
    CHECK(code(r) == "UNSUPPORTED");
    CHECK(rig.snapshot() == before);
    SECTION("a missing dependency names the uri") {
        doc["buffers"][0]["uri"] = "gone.bin";
        put(rig.read / "inner" / "x.gltf", doc.dump());
        const auto missing = rig.import(rig.read / "inner" / "x.gltf");
        CHECK(code(missing) == "NOT_FOUND");
        CHECK(rig.snapshot() == before);
    }
}

TEST_CASE("a failed .gltf import leaves every earlier file byte-identical, and a retry works", "[api][assets][adr2396]") {
    Rig rig("failed");
    writeGltf(rig.read / "ok.gltf", "tri.bin", "t.png", 1.0f);
    REQUIRE(rig.import(rig.read / "ok.gltf").success);
    writeGltf(rig.read / "bad" / "bad.gltf", "tri.bin", "", 1.0f);
    {
        json doc = json::parse(slurp(rig.read / "bad" / "bad.gltf"));
        doc["extensionsRequired"] = {"AVGEN_not_an_extension"}; // the loader refuses the file after the copy
        put(rig.read / "bad" / "bad.gltf", doc.dump());
    }
    const auto before = rig.snapshot();
    CHECK(code(rig.import(rig.read / "bad" / "bad.gltf")) == "UNSUPPORTED");
    CHECK(rig.snapshot() == before);
    writeGltf(rig.read / "bad" / "bad.gltf", "tri.bin", "", 1.0f);
    CHECK(rig.import(rig.read / "bad" / "bad.gltf").success); // the folder the failure left empty is not "taken"
}

TEST_CASE("textures and environments that do not decode are refused with no id", "[api][assets][adr2396]") {
    Rig rig("decode");
    const std::string junk = "this is not an image";
    const auto before = rig.snapshot();
    SECTION("text named .png") {
        put(rig.read / "bogus.png", junk);
        CHECK(code(rig.import(rig.read / "bogus.png")) == "UNSUPPORTED");
    }
    SECTION("text named .jpg") {
        put(rig.read / "bogus.jpg", junk);
        CHECK(code(rig.import(rig.read / "bogus.jpg")) == "UNSUPPORTED");
    }
    SECTION(".webp is not an importable type") {
        put(rig.read / "bogus.webp", junk);
        const auto r = rig.import(rig.read / "bogus.webp");
        CHECK(code(r) == "UNSUPPORTED");
    }
    SECTION("text named .hdr and .exr") {
        put(rig.read / "bogus.hdr", junk);
        put(rig.read / "bogus.exr", junk);
        CHECK(code(rig.import(rig.read / "bogus.hdr")) == "UNSUPPORTED");
        CHECK(code(rig.import(rig.read / "bogus.exr")) == "UNSUPPORTED");
    }
    SECTION("a PNG named .hdr is not an environment") {
        const std::vector<std::uint8_t> rgba(4 * 4 * 4, 90);
        REQUIRE(assets::writePng(rig.read / "ldr.hdr", 4, 4, rgba).has_value());
        CHECK(code(rig.import(rig.read / "ldr.hdr")) == "UNSUPPORTED");
    }
    CHECK(rig.snapshot() == before);
    const auto manifest = json::parse(slurp(rig.project / "assets" / "manifest.json"));
    CHECK(manifest.value("assets", json::array()).empty());
}

TEST_CASE("a texture or environment that decodes reports what the decoder read", "[api][assets][adr2396]") {
    Rig rig("facts");
    SECTION("a 64 px PNG") {
        const std::vector<std::uint8_t> rgba(64 * 64 * 4, 128);
        REQUIRE(assets::writePng(rig.read / "tex64.png", 64, 64, rgba).has_value());
        const auto r = rig.import(rig.read / "tex64.png");
        INFO(code(r));
        REQUIRE(r.success);
        CHECK(r.result.at("import").at("width") == 64);
        CHECK(r.result.at("import").at("height") == 64);
        CHECK(r.result.at("import").at("hdr") == false);
        CHECK(r.result.at("import").at("container") == "png");
        // a repeat is a duplicate and reports the same facts
        const auto again = rig.import(rig.read / "tex64.png");
        REQUIRE(again.success);
        CHECK(again.result.at("import").at("width") == 64);
    }
    SECTION("a Radiance HDR") {
        const std::vector<float> rgba(8 * 4 * 4, 0.5f);
        REQUIRE(assets::writeHdr(rig.read / "sky.hdr", 8, 4, rgba).has_value());
        const auto r = rig.import(rig.read / "sky.hdr");
        INFO(code(r));
        REQUIRE(r.success);
        CHECK(r.result.at("import").at("width") == 8);
        CHECK(r.result.at("import").at("hdr") == true);
        CHECK(r.result.at("import").at("bitDepth") == 32);
    }
}

TEST_CASE("audio the engine cannot decode (Ogg, M4A) is not offered, and is refused when named", "[api][assets][adr2396]") {
    Rig rig("audio");
    for (const char* name : {"tone.m4a", "tone.ogg", "tone.aiff", "tone.aif", "tone.wav", "tone.flac", "tone.mp3"}) {
        put(rig.read / name, "x");
    }
    const auto listed = rig.s->call("asset.list_importable", json{{"kind", "audio"}});
    REQUIRE(listed.success);
    std::vector<std::string> names;
    for (const auto& f : listed.result.at("files")) names.push_back(f.at("name").get<std::string>());
    for (const char* gone : {"tone.m4a", "tone.ogg"}) {
        CHECK(std::find(names.begin(), names.end(), gone) == names.end());
    }
    for (const char* kept : {"tone.wav", "tone.flac", "tone.mp3", "tone.aiff", "tone.aif"}) {
        CHECK(std::find(names.begin(), names.end(), kept) != names.end());
    }
    SECTION("a stem of an unlisted format") {
        const auto r = rig.s->call("audio.import_stem", json{{"file", (rig.read / "tone.ogg").string()}, {"key", "t"}});
        CHECK(code(r) == "UNSUPPORTED");
    }
    SECTION("an M4A is refused by asset.import_audio and nothing is kept") {
        const auto before = rig.snapshot();
        const auto r = rig.s->call("asset.import_audio", json{{"file", (rig.read / "tone.m4a").string()}});
        CHECK(code(r) == "UNSUPPORTED");
        CHECK(rig.snapshot() == before);
        CHECK_FALSE(fs::exists(rig.project / "audio" / "tone.m4a"));
    }
    SECTION("a file that does not decode leaves the audio arrangement as it was (ADR-2414)") {
        const auto clipsBefore = rig.engine.projectBlock("audio");
        const auto r = rig.s->call("asset.import_audio", json{{"file", (rig.read / "tone.m4a").string()}});
        CHECK(code(r) == "UNSUPPORTED");
        CHECK(rig.engine.projectBlock("audio") == clipsBefore);
        CHECK(rig.engine.audioPath().empty());
    }
}
