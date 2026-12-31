// ADR-2440..2444: the asset tools Studio's Edit, Render and Draft workspaces need. The cheap tier of asset.get, the CPU
// job kind (a worker thread reporting into the ordinary job table), asset.inspect, project.validate_start and
// asset.preview with its content-hashed cache. Every fixture is generated here: a few bytes of PNG, HDR and WAV, and a
// two-part GLB the fixture helper writes.

#include "ai/tool_api.hpp"
#include "api/cpu_jobs.hpp"
#include "api/jobs.hpp"
#include "api/session.hpp"
#include "app/engine.hpp"
#include "assets/asset_inspect.hpp"
#include "assets/asset_probe.hpp"
#include "assets/image.hpp"
#include "audio/audio_file.hpp"
#include "support/gltf_fixture.hpp"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <cstdlib>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>
#include <unistd.h>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

fs::path freshDir(const std::string& name) {
    const fs::path dir = fs::temp_directory_path() / ("avgen_asset_tools_" + name + "_" + std::to_string(getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    return fs::weakly_canonical(dir);
}

std::string code(const api::CallResult& r) {
    if (r.error) UNSCOPED_INFO(r.error->message);
    return r.error ? ai::toolErrorCodeName(r.error->code) : "none";
}

void checkOutput(const api::Session& s, const std::string& tool, const api::CallResult& r) {
    const ai::Tool* t = s.tools().find(tool);
    REQUIRE(t != nullptr);
    const auto problem = ai::validateAgainstSchema(t->definition.outputSchema, r.result, tool);
    INFO((problem ? problem->message : std::string{}) << "\n" << r.result.dump(2));
    CHECK_FALSE(problem.has_value());
}

struct Rig {
    fs::path root;
    fs::path read;
    fs::path write;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;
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
    }
    ~Rig() {
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    fs::path create(const std::string& path) {
        const auto r = s->call("project.create", json{{"path", std::filesystem::path(path).has_extension() || path.ends_with('/') ? path : path + "/"}, {"scene", "empty"}});
        INFO(code(r));
        REQUIRE(r.success);
        return fs::path(r.result.at("folder").get<std::string>());
    }
    // Starts a job tool and waits for it: the finished job's record.
    json runJob(const std::string& tool, const json& args) {
        const api::CallResult started = s->call(tool, args);
        INFO(tool << ": " << code(started));
        REQUIRE(started.success);
        REQUIRE(started.job.has_value()); // the envelope names the job, as for a render
        const api::CallResult done = s->call("job.wait", json{{"id", *started.job}, {"timeoutMs", 60000}});
        REQUIRE(done.success);
        return done.result;
    }
};

void writeTinyPng(const fs::path& file, std::uint32_t w, std::uint32_t h) {
    std::vector<std::uint8_t> rgba(static_cast<std::size_t>(w) * h * 4);
    for (std::uint32_t y = 0; y < h; ++y) {
        for (std::uint32_t x = 0; x < w; ++x) {
            std::uint8_t* p = &rgba[(static_cast<std::size_t>(y) * w + x) * 4];
            p[0] = static_cast<std::uint8_t>(x * 255 / std::max(w - 1, 1u));
            p[1] = static_cast<std::uint8_t>(y * 255 / std::max(h - 1, 1u));
            p[2] = 90;
            p[3] = 255;
        }
    }
    REQUIRE(assets::writePng(file, w, h, rgba).has_value());
}

fs::path writeColumnGlb(const std::string& name) {
    std::vector<testsupport::GlbMesh> meshes(2);
    meshes[0].node = "Column_Body";
    meshes[0].material = "Stone";
    meshes[0].skinned = true;
    testsupport::appendBox(meshes[0], {-0.5f, 0.0f, -0.5f}, {0.5f, 2.0f, 0.5f});
    meshes[1].node = "Column_Base";
    meshes[1].material = "Glow";
    testsupport::appendPlane(meshes[1], {-1.0f, -1.0f}, {1.0f, 1.0f}, 0.0f);
    return testsupport::writeMeshesGlb(name, meshes);
}

} // namespace

TEST_CASE("asset.get cheap tier: file facts and headers, with no decode", "[api][assets][assettools]") {
    Rig rig("cheap");
    writeTinyPng(rig.read / "tex.png", 64, 32);
    std::ofstream(rig.read / "broken.png") << "this is not a png";
    {
        std::vector<float> hdr(static_cast<std::size_t>(16) * 8 * 4, 0.5f);
        REQUIRE(assets::writeHdr(rig.read / "sky.hdr", 16, 8, hdr).has_value());
    }
    audio::AudioFile::fromInterleaved(std::vector<float>(2 * 4800, 0.25f), 2, 48000).writeWav(rig.read / "tone.wav").value();
    fs::copy_file(writeColumnGlb("assettools_cheap"), rig.read / "column.glb", fs::copy_options::overwrite_existing);

    const auto png = rig.s->call("asset.get", json{{"id", (rig.read / "tex.png").string()}});
    INFO(code(png));
    REQUIRE(png.success);
    checkOutput(*rig.s, "asset.get", png);
    CHECK(png.result.at("kind") == "texture");
    CHECK(png.result.at("decodable") == true);
    CHECK(png.result.at("file").at("exists") == true);
    CHECK(png.result.at("file").at("size") == fs::file_size(rig.read / "tex.png"));
    CHECK(png.result.at("file").at("modified").is_string());
    CHECK(png.result.at("header").at("width") == 64);
    CHECK(png.result.at("header").at("height") == 32);
    CHECK(png.result.at("header").at("bitDepth") == 8);
    CHECK(png.result.at("header").at("container") == "png");
    CHECK(png.result.at("preview").is_null());

    const auto hdr = rig.s->call("asset.get", json{{"id", (rig.read / "sky.hdr").string()}});
    REQUIRE(hdr.success);
    CHECK(hdr.result.at("kind") == "environment");
    CHECK(hdr.result.at("header").at("hdr") == true);
    CHECK(hdr.result.at("header").at("width") == 16);
    CHECK(hdr.result.at("header").at("bitDepth") == 32);

    const auto wav = rig.s->call("asset.get", json{{"id", (rig.read / "tone.wav").string()}});
    REQUIRE(wav.success);
    CHECK(wav.result.at("kind") == "audio");
    CHECK(wav.result.at("header").at("sampleRate") == 48000);
    CHECK(wav.result.at("header").at("channels") == 2);
    CHECK(wav.result.at("header").at("declaredFrames") == 4800);

    const auto glb = rig.s->call("asset.get", json{{"id", (rig.read / "column.glb").string()}});
    REQUIRE(glb.success);
    CHECK(glb.result.at("kind") == "model");
    CHECK(glb.result.at("header").at("container") == "glb");
    CHECK(glb.result.at("header").at("version") == "2.0");

    // A file that will not parse is a success with the reason, so a UI can show a broken file.
    const auto broken = rig.s->call("asset.get", json{{"id", (rig.read / "broken.png").string()}});
    REQUIRE(broken.success);
    CHECK(broken.result.at("decodable") == false);
    CHECK(broken.result.at("header").is_null());
    CHECK(broken.result.at("headerError").is_string());
}

TEST_CASE("asset.get reports drift against the manifest by size, and a cached preview", "[api][assets][assettools]") {
    Rig rig("drift");
    const fs::path project = rig.create("drift");
    writeTinyPng(rig.read / "tex.png", 32, 32);
    const auto imported = rig.s->call("asset.import", json{{"file", (rig.read / "tex.png").string()}});
    REQUIRE(imported.success);
    const std::string id = imported.result.at("id").get<std::string>();
    const auto before = rig.s->call("asset.get", json{{"id", id}});
    REQUIRE(before.success);
    CHECK(before.result.at("drift") == "none");
    // Something rewrites the file behind the manifest's back.
    writeTinyPng(project / "assets" / "textures" / "tex.png", 48, 48);
    const auto after = rig.s->call("asset.get", json{{"id", id}});
    REQUIRE(after.success);
    CHECK(after.result.at("drift") == "size");
    CHECK(after.result.at("header").at("width") == 48);
    // A project asset the manifest never heard of.
    writeTinyPng(project / "assets" / "textures" / "stray.png", 8, 8);
    const auto stray = rig.s->call("asset.get", json{{"id", "asset://project/textures/stray.png"}});
    REQUIRE(stray.success);
    CHECK(stray.result.at("drift") == "unlisted");
}

TEST_CASE("the CPU job runner: progress, cancel, the cap, and a join when it goes", "[api][jobs][cpujobs]") {
    api::JobTable table;
    std::atomic<bool> release{false};
    std::atomic<int> started{0};
    {
        api::CpuJobRunner runner;
        const auto submit = [&](const std::string& id) {
            return runner.submit(std::shared_ptr<api::JobTable>(&table, [](api::JobTable*) {}), id,
                                 [&](api::CpuJobContext& job) {
                                     ++started;
                                     api::CpuJobOutcome out;
                                     job.progress(0.5, "halfway");
                                     while (!release.load()) {
                                         if (job.cancelled()) {
                                             out.error = ai::ToolError{ai::ToolErrorCode::Cancelled, "stopped", "", nullptr};
                                             return out;
                                         }
                                         std::this_thread::sleep_for(std::chrono::milliseconds(2));
                                     }
                                     out.result = json{{"ok", true}};
                                     return out;
                                 });
        };
        std::vector<std::string> ids;
        for (std::size_t i = 0; i < api::CpuJobRunner::kMaxUnfinished; ++i) {
            ids.push_back(table.create("test", "inspect", json::object(), {}));
            REQUIRE_FALSE(submit(ids.back()).has_value());
        }
        // The cap: one more is BUSY, and the caller discards its record.
        const std::string extra = table.create("test", "inspect", json::object(), {});
        const auto refused = submit(extra);
        REQUIRE(refused.has_value());
        CHECK(refused->code == ai::ToolErrorCode::Busy);
        table.discard(extra);

        // Progress and phase reach the record while the job runs.
        for (int i = 0; i < 500 && started.load() < static_cast<int>(ids.size()); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        for (int i = 0; i < 500; ++i) {
            const auto r = table.get(ids[0]);
            if (r->progress >= 0.5) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        const auto running = table.get(ids[0]);
        CHECK(running->state == api::JobState::Running);
        CHECK(running->phase == "halfway");
        CHECK(running->progress == 0.5);

        // Cancel one: it ends Cancelled with no error recorded.
        REQUIRE(table.requestCancel(ids[0]));
        const auto cancelled = table.wait(ids[0], std::chrono::seconds(10));
        REQUIRE(cancelled.has_value());
        CHECK(cancelled->state == api::JobState::Cancelled);
        CHECK_FALSE(cancelled->error.has_value());

        // Let one finish; the rest are cancelled by the runner's destructor.
        release = true;
        const auto done = table.wait(ids[1], std::chrono::seconds(10));
        CHECK(done->state == api::JobState::Succeeded);
        CHECK(done->result.at("ok") == true);
        CHECK(done->progress == 1.0);
        release = false;
    }
    // The destructor cancelled and joined the rest: nothing is still running.
    CHECK(table.unfinished() == 0);
}

TEST_CASE("a job that throws fails INTERNAL and the session survives", "[api][jobs][cpujobs]") {
    api::JobTable table;
    api::CpuJobRunner runner;
    const std::string id = table.create("test", "inspect", json::object(), {});
    REQUIRE_FALSE(runner.submit(std::shared_ptr<api::JobTable>(&table, [](api::JobTable*) {}), id,
                                [](api::CpuJobContext&) -> api::CpuJobOutcome { throw std::runtime_error("boom"); })
                      .has_value());
    const auto r = table.wait(id, std::chrono::seconds(10));
    REQUIRE(r.has_value());
    CHECK(r->state == api::JobState::Failed);
    REQUIRE(r->error.has_value());
    CHECK(r->error->code == ai::ToolErrorCode::Internal);
}

TEST_CASE("asset.inspect: a model's structure, then its load, as a job", "[api][assets][assettools][inspect]") {
    Rig rig("inspect");
    fs::copy_file(writeColumnGlb("assettools_inspect"), rig.read / "column.glb", fs::copy_options::overwrite_existing);
    rig.create("inspect");
    const auto imported = rig.s->call("asset.import", json{{"file", (rig.read / "column.glb").string()}});
    REQUIRE(imported.success);
    const std::string id = imported.result.at("id").get<std::string>();

    const json structure = rig.runJob("asset.inspect", json{{"id", id}});
    CHECK(structure.at("state") == "succeeded");
    CHECK(structure.at("kind") == "inspect");
    CHECK(structure.at("tool") == "asset.inspect");
    CHECK(structure.at("progress") == 1.0);
    const json& result = structure.at("result");
    CHECK(result.at("id") == id);
    CHECK(result.at("depth") == "structure");
    CHECK(result.at("hashMatches") == true);
    const json& model = result.at("model");
    CHECK(model.at("container") == "glb");
    CHECK(model.at("totals").at("triangles") == 14);
    CHECK(model.at("meshes").size() == 2);
    CHECK(model.at("materials").size() == 2);
    REQUIRE(model.at("skins").size() == 1);
    CHECK(model.at("skins")[0].at("skinJoints") == 1);
    CHECK(model.at("nodes").size() >= 2);
    CHECK_FALSE(model.contains("engine")); // structure decodes nothing
    CHECK(model.at("bounds").at("approximate") == true);

    const json load = rig.runJob("asset.inspect", json{{"id", id}, {"depth", "load"}});
    CHECK(load.at("state") == "succeeded");
    const json& engine = load.at("result").at("model").at("engine");
    CHECK(engine.at("triangles") == 14);
    CHECK(engine.at("rigs") == 1);
    CHECK(load.at("result").at("model").at("bounds").at("approximate") == false);
    CHECK(load.at("result").at("model").at("bounds").at("max")[1].get<double>() > 1.9);

    // The job record is in job.list with its kind, like any other job.
    const auto listed = rig.s->call("job.list", json::object());
    REQUIRE(listed.success);
    checkOutput(*rig.s, "job.list", listed);
    CHECK(listed.result.at("jobs").size() == 2);
}

TEST_CASE("asset.inspect: empty nodes, skin versus rig joints, a missing image, a mesh-only animation",
          "[api][assets][assettools][inspect]") {
    // A hand-written .gltf: Root(empty) > Hips(empty) > Joint (skin joint) with a skinned mesh; an image that is not
    // there; one animation that targets a plain mesh node.
    const fs::path dir = freshDir("structure");
    const json doc = json::parse(R"({
      "asset":{"version":"2.0","generator":"test"},
      "scene":0,"scenes":[{"nodes":[0,3]}],
      "nodes":[
        {"name":"Root","children":[1]},
        {"name":"Hips","children":[2]},
        {"name":"Joint"},
        {"name":"Body","mesh":0,"skin":0}],
      "skins":[{"name":"Rig","joints":[2]}],
      "meshes":[{"name":"M","primitives":[{"attributes":{"POSITION":0},"indices":1,"material":0}]}],
      "materials":[{"name":"Mat","pbrMetallicRoughness":{"baseColorTexture":{"index":0}},"normalTexture":{"index":0}}],
      "textures":[{"source":0}],
      "images":[{"uri":"missing.png"}],
      "accessors":[{"count":3,"type":"VEC3","componentType":5126,"min":[0,0,0],"max":[1,1,0]},
                   {"count":3,"type":"SCALAR","componentType":5123},
                   {"count":2,"type":"SCALAR","componentType":5126,"min":[0],"max":[4.0]}],
      "animations":[{"name":"Bob","channels":[{"sampler":0,"target":{"node":3,"path":"translation"}}],
                     "samplers":[{"input":2,"output":2}]}],
      "extensionsRequired":["KHR_draco_mesh_compression"]})");
    const json s = assets::describeGltfStructure(doc, dir, 500);
    // Empty ancestors are in the tree, and the rig counts them while the skin does not.
    CHECK(s.at("nodes")[0].at("kind") == "empty");
    CHECK(s.at("nodes")[0].at("isRigAncestor") == true);
    CHECK(s.at("nodes")[1].at("parent") == 0);
    CHECK(s.at("nodes")[2].at("isSkinJoint") == true);
    CHECK(s.at("nodes")[3].at("kind") == "skinned");
    CHECK(s.at("skins")[0].at("skinJoints") == 1);
    CHECK(s.at("skins")[0].at("rigJoints") == 3);
    // The image is named, missing, and read in two colour spaces.
    CHECK(s.at("images")[0].at("exists") == false);
    CHECK(s.at("images")[0].at("usedAs").at("srgb") == true);
    CHECK(s.at("images")[0].at("usedAs").at("linear") == true);
    CHECK(s.at("dependencies")[0].at("kind") == "image");
    // An animation that moves no skin joint is one the loader drops.
    CHECK(s.at("animations")[0].at("seconds") == 4.0);
    CHECK(s.at("animations")[0].at("imported") == false);
    CHECK(s.at("extensions").at("unsupported")[0] == "KHR_draco_mesh_compression");
    // The cap on the lists.
    const json capped = assets::describeGltfStructure(doc, dir, 2);
    CHECK(capped.at("nodes").size() == 2);
    CHECK(capped.at("truncated") == true);
    std::error_code ec;
    fs::remove_all(dir, ec);
}

TEST_CASE("asset.inspect: textures, environments and audio; errors are immediate", "[api][assets][assettools][inspect]") {
    Rig rig("inspectkinds");
    writeTinyPng(rig.read / "tex.png", 40, 20);
    {
        std::vector<float> px(static_cast<std::size_t>(20) * 10 * 4, 0.25f);
        REQUIRE(assets::writeHdr(rig.read / "sky.hdr", 20, 10, px).has_value());
        std::vector<float> odd(static_cast<std::size_t>(30) * 10 * 4, 0.25f);
        REQUIRE(assets::writeHdr(rig.read / "odd.hdr", 30, 10, odd).has_value());
    }
    audio::AudioFile::fromInterleaved(std::vector<float>(2 * 2400, 0.5f), 2, 48000).writeWav(rig.read / "tone.wav").value();

    const json tex = rig.runJob("asset.inspect", json{{"id", (rig.read / "tex.png").string()}, {"depth", "load"}});
    CHECK(tex.at("state") == "succeeded");
    CHECK(tex.at("result").at("texture").at("header").at("width") == 40);
    CHECK(tex.at("result").at("texture").at("stats").at("max").get<double>() <= 1.0);
    const json sky = rig.runJob("asset.inspect", json{{"id", (rig.read / "sky.hdr").string()}, {"depth", "load"}});
    CHECK(sky.at("result").at("environment").at("engineReadsAs") == "rgba32Float");
    CHECK(sky.at("result").at("environment").at("stats").at("mean").get<double>() > 0.2);
    CHECK(sky.at("result").at("environment").at("notes").empty()); // 2:1
    const json odd = rig.runJob("asset.inspect", json{{"id", (rig.read / "odd.hdr").string()}});
    CHECK(odd.at("result").at("environment").at("notes").size() == 1); // 3:1, not 2:1
    const json wav = rig.runJob("asset.inspect", json{{"id", (rig.read / "tone.wav").string()}, {"depth", "load"}});
    CHECK(wav.at("result").at("audio").at("frames") == 2400);
    CHECK(wav.at("result").at("audio").at("peak").get<double>() > 0.4);
    CHECK(wav.at("result").at("audio").at("silent") == false);

    // Refusals come back at once, before any job exists.
    const auto missing = rig.s->call("asset.inspect", json{{"id", (rig.read / "nope.png").string()}});
    CHECK(code(missing) == "NOT_FOUND");
    CHECK_FALSE(missing.job.has_value());
    const auto badDepth = rig.s->call("asset.inspect", json{{"id", (rig.read / "tex.png").string()}, {"depth", "deep"}});
    CHECK(code(badDepth) == "INVALID_ARGUMENTS");
    rig.create("scenes");
    std::ofstream(rig.read / "thing.json") << "{}";
    const auto scene = rig.s->call("asset.inspect", json{{"id", (rig.read / "thing.json").string()}});
    CHECK(code(scene) == "UNSUPPORTED");
}

TEST_CASE("project.validate_start: the same report as project.validate, as a job", "[api][assets][assettools][validate]") {
    Rig rig("validate");
    rig.create("val");
    const auto sync = rig.s->call("project.validate", json::object());
    REQUIRE(sync.success);
    const json job = rig.runJob("project.validate_start", json::object());
    CHECK(job.at("state") == "succeeded");
    CHECK(job.at("kind") == "validate");
    CHECK(job.at("result").at("valid") == sync.result.at("valid"));
    CHECK(job.at("result").at("findings") == sync.result.at("findings"));
    CHECK(job.at("result").at("file") == "(session)");
    // A project named by path, and a path outside the roots.
    const fs::path file = rig.write / "val" / "val.json";
    const json byPath = rig.runJob("project.validate_start", json{{"path", file.string()}});
    CHECK(byPath.at("state") == "succeeded");
    CHECK(byPath.at("result").at("file") == file.string());
    const auto outside = rig.s->call("project.validate_start", json{{"path", "/etc/hosts"}});
    CHECK(code(outside) == "PERMISSION_DENIED");
}

TEST_CASE("asset.preview: thumbnails by content hash, in a cache the catalogue ignores", "[api][assets][assettools][preview]") {
    Rig rig("preview");
    const fs::path project = rig.create("prev");
    writeTinyPng(rig.read / "tex.png", 200, 100);
    fs::copy_file(writeColumnGlb("assettools_preview"), rig.read / "column.glb", fs::copy_options::overwrite_existing);
    const std::string tex = rig.s->call("asset.import", json{{"file", (rig.read / "tex.png").string()}}).result.at("id");
    const std::string glb = rig.s->call("asset.import", json{{"file", (rig.read / "column.glb").string()}}).result.at("id");

    const json first = rig.runJob("asset.preview", json{{"id", tex}, {"width", 64}, {"height", 64}});
    REQUIRE(first.at("state") == "succeeded");
    const json& r = first.at("result");
    CHECK(r.at("cached") == false);
    CHECK(r.at("width") == 64);
    CHECK(r.at("height") == 32); // aspect kept
    const fs::path png = r.at("path").get<std::string>();
    CHECK(png.parent_path() == project / ".avgen" / "previews");
    CHECK(png.filename().string().starts_with(r.at("sourceSha256").get<std::string>()));
    REQUIRE(fs::exists(png));
    const auto decoded = assets::loadImage(png, true);
    REQUIRE(decoded.has_value());
    CHECK(decoded->width == 64);
    CHECK(first.at("outputs").size() == 1);

    // The second call is a cache hit with the same bytes.
    const json second = rig.runJob("asset.preview", json{{"id", tex}, {"width", 64}, {"height", 64}});
    CHECK(second.at("result").at("cached") == true);
    CHECK(second.at("result").at("sha256") == r.at("sha256"));
    // asset.get now says so, without generating anything.
    const auto got = rig.s->call("asset.get", json{{"id", tex}});
    REQUIRE(got.success);
    // (asset.get looks up the default 128 box; a 64 box is cached under its own name.)
    const json def = rig.runJob("asset.preview", json{{"id", tex}});
    CHECK(def.at("result").at("cached") == false);
    const auto got2 = rig.s->call("asset.get", json{{"id", tex}});
    REQUIRE(got2.success);
    CHECK(got2.result.at("preview").at("cached") == true);

    // A model: drawn on the CPU, with colour in it (the background is grey).
    const json model = rig.runJob("asset.preview", json{{"id", glb}, {"width", 96}, {"height", 96}});
    REQUIRE(model.at("state") == "succeeded");
    CHECK(model.at("result").at("method") == "software raster");
    const auto mimg = assets::loadImage(model.at("result").at("path").get<std::string>(), true);
    REQUIRE(mimg.has_value());
    // Anything that is not the background's grey gradient is the model.
    std::size_t drawn = 0;
    for (std::size_t y = 0; y < mimg->height; ++y) {
        const int background = static_cast<int>(34 + 22 * y / mimg->height);
        for (std::size_t x = 0; x < mimg->width; ++x) {
            drawn += std::abs(static_cast<int>(mimg->data[(y * mimg->width + x) * 4]) - background) > 8 ? 1 : 0;
        }
    }
    CHECK(drawn > 300);

    // The cache folder is not an asset: no catalogue lists a preview.
    const auto listed = rig.s->call("asset.list", json{{"query", "thumb"}});
    REQUIRE(listed.success);
    CHECK(listed.result.at("assets").empty());

    // Not a previewable kind; a bad size.
    const auto bad = rig.s->call("asset.preview", json{{"id", tex}, {"width", 4}});
    CHECK(code(bad) == "OUT_OF_RANGE");
}

TEST_CASE("asset.preview with no writable project caches in the session scratch folder", "[api][assets][assettools][preview]") {
    Rig rig("previewscratch");
    writeTinyPng(rig.read / "tex.png", 40, 40);
    const json done = rig.runJob("asset.preview", json{{"id", (rig.read / "tex.png").string()}});
    REQUIRE(done.at("state") == "succeeded");
    const fs::path png = done.at("result").at("path").get<std::string>();
    CHECK(fs::exists(png));
    CHECK(png.parent_path().filename() == "previews");
    CHECK(png.string().find(".avgen") == std::string::npos);
}
