// Words over the picture that an agent puts there (ADR-3393): made, changed, undone, saved and reopened, moved by routes
// and look pickers, and never at the cost of a layer the person made.

#include "ai/tool_api.hpp"
#include "api/session.hpp"
#include "app/edit_capture.hpp"
#include "app/engine.hpp"
#include "comp/font.hpp"
#include "ui/edit_history.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <set>
#include <unistd.h>

using namespace avgen;
using Catch::Approx;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

struct Rig {
    fs::path root;
    app::Engine engine{app::EngineMode::Offline};
    api::LocalHost host{engine};
    std::unique_ptr<api::Session> s;
    fs::path project;
    double seconds = 0.0;

    explicit Rig(const std::string& name)
        : root(fs::weakly_canonical(fs::temp_directory_path()) / ("avgen_txt_" + name + "_" + std::to_string(getpid()))) {
        fs::remove_all(root);
        fs::create_directories(root);
        api::SessionOptions o;
        o.client = api::ClientInfo{api::ClientKind::Test, "test", "1"};
        o.permissions.writeRoots = {root};
        auto made = api::Session::create(std::move(o), host);
        REQUIRE(made.has_value());
        s = std::move(*made);
        s->pump();
        project = ok("project.create", json{{"path", "words"}, {"scene", "empty"}}).at("file").get<std::string>();
    }
    ~Rig() {
        s.reset();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    json ok(const char* tool, const json& args) {
        const auto r = s->call(tool, args);
        INFO(tool << ": " << r.toWire().dump());
        REQUIRE(r.success);
        return r.result;
    }
    api::CallResult refused(const char* tool, const json& args) {
        auto r = s->call(tool, args);
        INFO(tool << ": " << r.toWire().dump());
        REQUIRE_FALSE(r.success);
        return r;
    }
    json layers() { return ok("overlay.list", json::object()).at("layers"); }
    void run(int frames) {
        for (int i = 0; i < frames; ++i) {
            seconds += 1.0 / 60.0;
            engine.update(FrameTime{seconds, 1.0 / 60.0, static_cast<std::uint64_t>(seconds * 60.0)});
        }
    }
};

} // namespace

TEST_CASE("overlay.text makes words, then changes only the fields it is given", "[overlay-tool][api][adr3393]") {
    Rig rig("set");
    const json dry = rig.ok("overlay.text", {{"name", "title"}, {"text", "NIGHT"}, {"dryRun", true}});
    CHECK(dry.at("changed") == false);
    CHECK(rig.engine.layers().empty());

    const json made = rig.ok("overlay.text", {{"name", "title"}, {"text", "NIGHT"}, {"size", 0.2}, {"position", {0.5, 0.8}}, {"color", {1.0, 0.5, 0.25}}});
    CHECK(made.at("created") == true);
    CHECK(made.at("warnings").empty());
    const std::string base = "layers/" + std::to_string(made.at("id").get<int>()) + "/";
    CHECK(made.at("layer").at("parameters").at("opacity") == base + "opacity");
    REQUIRE(rig.engine.params().find(base + "size") != nullptr);
    CHECK(rig.engine.params().find(base + "size")->baseComponent(0) == Approx(0.2f));

    // A value moved by its parameter stays when another field is set.
    rig.ok("parameter.set", {{"path", base + "opacity"}, {"value", 0.4}});
    const json changed = rig.ok("overlay.text", {{"name", "title"}, {"text", "NIGHT\nDRIVE"}, {"glow", 0.05}});
    CHECK(changed.at("created") == false);
    CHECK(changed.at("id") == made.at("id"));
    CHECK(changed.at("layer").at("text") == "NIGHT\nDRIVE");
    CHECK(changed.at("layer").at("opacity").get<float>() == Approx(0.4f));
    CHECK(changed.at("layer").at("size").get<float>() == Approx(0.2f));
    CHECK(rig.engine.params().find(base + "glow")->baseComponent(0) == Approx(0.05f));
    CHECK(rig.ok("overlay.text", {{"name", "title"}, {"glow", changed.at("layer").at("glow")}}).at("changed") == false);

    const json frame = rig.ok("overlay.shape", {{"name", "frame"}, {"shape", "rectangle"}, {"size", {1.6, 0.9}}, {"color", {0, 0, 0, 0}}, {"strokeWidth", 0.004}, {"order", "bottom"}});
    CHECK(rig.layers().at(0).at("id") == frame.at("id"));
    CHECK(rig.refused("overlay.text", {{"name", "frame"}, {"text", "x"}}).error->code == ai::ToolErrorCode::InvalidArguments);
    CHECK(rig.ok("overlay.text", {{"name", "long"}, {"text", std::string(80, 'W')}, {"size", 0.3}}).at("warnings").size() == 1u);
    CHECK(rig.refused("overlay.text", {{"name", "long"}, {"text", std::string(1001, 'W')}}).error->code == ai::ToolErrorCode::InvalidArguments);
}

TEST_CASE("overlay.list says where on the picture a layer is", "[overlay-tool][api][adr3393]") {
    Rig rig("box");
    // 0.4 by 0.2 of the height, its middle a quarter in from the left and 0.75 up; the picture is 16:9
    const json put = rig.ok("overlay.shape", {{"name", "plate"}, {"shape", "rectangle"}, {"size", {0.4, 0.2}}, {"position", {0.25, 0.75}}}).at("layer").at("box");
    CHECK(put.at("left").get<float>() == Approx(0.25f - 0.2f * 9.0f / 16.0f));
    CHECK(put.at("right").get<float>() == Approx(0.25f + 0.2f * 9.0f / 16.0f));
    CHECK(put.at("top").get<float>() == Approx(0.15f));
    CHECK(put.at("bottom").get<float>() == Approx(0.35f));
    rig.ok("overlay.shape", {{"name", "plate"}, {"rotation", 90.0}});
    const json turned = rig.layers().at(0).at("box");
    CHECK(turned.at("top").get<float>() == Approx(0.05f));
    CHECK(turned.at("bottom").get<float>() == Approx(0.45f));
    if (comp::fontBackend().available()) {
        rig.ok("overlay.text", {{"name", "t"}, {"text", "II"}});
        const auto width = [&] { const json b = rig.layers().at(1).at("box"); return b.at("right").get<float>() - b.at("left").get<float>(); };
        const float narrow = width();
        CHECK(narrow > 0.0f);
        rig.ok("overlay.text", {{"name", "t"}, {"text", "WWWW"}});
        CHECK(width() > narrow * 2.0f);
    }
}

TEST_CASE("words in the Mac's own font are drawn with it, in every weight", "[overlay-tool][api][font]") {
    if (!comp::fontBackend().available()) {
        SKIP("no type engine in this build");
    }
    Rig rig("system");
    std::set<std::string> faces;
    for (const float weight : {-0.8f, 0.0f, 0.4f, 0.62f}) {
        const json face = rig.ok("overlay.text", {{"name", "t"}, {"text", "Night"}, {"font", "System"}, {"weight", weight}}).at("layer").at("font");
        CHECK(face.at("asked") == "System");
        CHECK(face.at("substituted") == false);
        const auto drawn = face.at("drawn").get<std::string>();
        CHECK(drawn.starts_with(".SF")); // macOS's name for San Francisco, which asking by name does not find
        faces.insert(drawn);
    }
    CHECK(faces.size() == 4);
    CHECK(rig.ok("overlay.text", {{"name", "t"}, {"font", "san francisco"}}).at("layer").at("font").at("asked") == "System");
    CHECK(rig.ok("overlay.list", {{"fonts", "system"}}).at("fonts").at(0) == "System");
    // The project keeps the word, and the font is the same when it opens again.
    const json block = rig.engine.projectBlock("composition");
    CHECK(block.at("layers").at(0).at("font").at("family") == "System");
    REQUIRE(rig.engine.applyProjectBlocks({{"composition", block}}).has_value());
    CHECK(rig.layers().at(0).at("font").at("drawn").get<std::string>().ends_with("Black"));
    if (comp::FontDesc pro{.family = "SF Pro Display"}; comp::fontBackend().resolve(pro).substituted) { // a download of its own
        CHECK(rig.refused("overlay.text", {{"name", "t"}, {"font", "SF Pro Display"}}).error->details.at("nearest").dump().find("\"System\"") != std::string::npos);
    }
    CHECK(rig.refused("overlay.text", {{"name", "t"}, {"font", "Systemm Sans"}}).error->code == ai::ToolErrorCode::NotFound);
}

TEST_CASE("a font that is not installed is refused with the nearest names", "[overlay-tool][api][adr3393]") {
    if (!comp::fontBackend().available()) {
        SKIP("no type engine in this build");
    }
    Rig rig("font");
    const auto r = rig.refused("overlay.text", {{"name", "t"}, {"text", "A"}, {"font", "Helvetca Neue"}});
    CHECK(r.error->code == ai::ToolErrorCode::NotFound);
    CHECK(r.error->details.at("nearest").dump().find("Helvetica Neue") != std::string::npos);
    CHECK(rig.engine.layers().empty());
    const json face = rig.ok("overlay.text", {{"name", "t"}, {"text", "A"}, {"font", "HelveticaNeue-Bold"}}).at("layer").at("font");
    CHECK(face.at("drawn") == "HelveticaNeue-Bold");
    CHECK(face.at("substituted") == false);
    CHECK(rig.ok("overlay.list", {{"fonts", "helvetica"}}).at("fonts").size() >= 1);
    // A file from a machine with a font this one lacks still opens, and says what it is drawn with.
    json block = rig.engine.projectBlock("composition");
    block["layers"][0]["font"] = {{"family", "No Such Face"}, {"fallback", "Helvetica"}};
    REQUIRE(rig.engine.applyProjectBlocks({{"composition", block}}).has_value());
    CHECK(rig.layers().at(0).at("font").at("substituted") == true);
}

TEST_CASE("words an agent makes leave the person's layers as they are", "[overlay-tool][api][adr3393]") {
    Rig rig("theirs");
    comp::TextLayer& theirs = rig.engine.addTextLayer("MINE");
    theirs.name = "title";
    const std::uint32_t id = theirs.id;
    const comp::Layer* where = &theirs;
    const json was = rig.layers().at(0);
    CHECK(was.at("owner") == "person");

    CHECK(rig.refused("overlay.text", {{"name", "title"}, {"text", "YOURS"}}).error->code == ai::ToolErrorCode::Conflict);
    CHECK(rig.refused("overlay.remove", {{"name", "title"}}).error->code == ai::ToolErrorCode::NotFound);
    // after the refusals: a rollback reads the scene again, which registers every parameter anew
    const params::IParameter* opacity = rig.engine.params().find(theirs.parameterPath("opacity"));
    rig.ok("overlay.text", {{"name", "other"}, {"text", "YOURS"}, {"order", "top"}});
    rig.ok("overlay.text", {{"name", "other"}, {"text", "OURS"}});
    CHECK(rig.layers().at(0) == was);
    CHECK(rig.layers().at(1).at("owner") == "assistant");
    CHECK(rig.engine.layers().find(id) == where);
    CHECK(rig.engine.params().find(theirs.parameterPath("opacity")) == opacity);
    rig.ok("overlay.remove", {{"name", "other"}});
    CHECK(rig.layers().size() == 1);
    CHECK(rig.layers().at(0) == was);

    // Asked for, by its id, it is changed and stays theirs.
    rig.ok("overlay.text", {{"id", id}, {"text", "MINE TOO"}});
    CHECK(rig.layers().at(0).at("text") == "MINE TOO");
    CHECK(rig.layers().at(0).at("owner") == "person");
}

TEST_CASE("a sequence's words are listed as its own and not edited here", "[overlay-tool][api][adr3393]") {
    Rig rig("sequence");
    comp::TextLayer& cue = rig.engine.addTextLayer("LYRIC");
    cue.name = "seq:verse";
    const std::uint32_t id = cue.id;
    rig.ok("overlay.text", {{"name", "title"}, {"text", "NIGHT"}});
    CHECK(rig.layers().at(0).at("owner") == "sequence");
    CHECK(rig.refused("overlay.text", {{"id", id}, {"text", "X"}}).error->code == ai::ToolErrorCode::Conflict);
    CHECK(rig.refused("overlay.remove", {{"id", id}}).error->code == ai::ToolErrorCode::Conflict);
    CHECK(rig.refused("overlay.text", {{"name", "seq:mine"}, {"text", "X"}}).error->code == ai::ToolErrorCode::InvalidArguments);
    rig.ok("overlay.remove", {{"name", "title"}});
    REQUIRE(rig.engine.layers().size() == 1);
    CHECK(rig.engine.layers().find(id) != nullptr);
}

TEST_CASE("the refusal of a sequence's words names the tool that changes them", "[overlay-tool][api][adr3393]") {
    Rig rig("cue");
    rig.ok("sequence.add_overlay", {{"text", "LYRIC"}, {"start", 0.0}, {"end", 4.0}, {"id", "verse"}});
    REQUIRE(rig.layers().size() == 1u);
    const auto refusal = rig.refused("overlay.text", {{"id", rig.layers().at(0).at("id")}, {"text", "CHORUS"}});
    CHECK(refusal.error->details.at("tool") == "document.patch");
    // and that tool does
    rig.ok("document.patch", {{"document", "project"}, {"patch", json::array({{{"op", "replace"}, {"path", "/sequence/overlays/0/content"}, {"value", "CHORUS"}}})}});
    REQUIRE(rig.layers().size() == 1u);
    CHECK(rig.layers().at(0).at("text") == "CHORUS");
}

TEST_CASE("each edit of the words is one undo step and an undone removal brings values and routes back", "[overlay-tool][api][undo][adr3393]") {
    Rig rig("undo");
    ui::EditHistory history;
    const auto edit = [&](const char* tool, const json& args) {
        app::EditCapture capture;
        capture.begin(rig.engine);
        const json out = rig.ok(tool, args);
        history.push(capture.finish(rig.engine, tool));
        return out;
    };
    const json made = edit("overlay.text", {{"name", "title"}, {"text", "NIGHT"}, {"glowColor", {0.2, 0.4, 0.6}}});
    const std::string opacity = made.at("layer").at("parameters").at("opacity").get<std::string>();
    edit("overlay.text", {{"name", "title"}, {"text", "DAY"}});
    rig.ok("modulation.create", {{"source", "audio.bass"}, {"target", opacity}, {"amount", 0.5}});
    const json was = rig.layers();
    edit("overlay.remove", {{"name", "title"}});
    REQUIRE(history.undoSize() == 3);
    CHECK(rig.engine.params().find(opacity) == nullptr);
    REQUIRE(history.undo(rig.engine).ok());
    CHECK(rig.layers() == was); // the glow's colour too, though the glow is 0
    REQUIRE(rig.engine.params().find(opacity) != nullptr);
    const auto& routes = rig.engine.modulator().routes();
    CHECK(std::any_of(routes.begin(), routes.end(), [&](const auto& r) { return r.target == opacity; }));
    REQUIRE(history.undo(rig.engine).ok());
    CHECK(rig.layers().at(0).at("text") == "NIGHT");
    REQUIRE(history.undo(rig.engine).ok());
    CHECK(rig.engine.layers().empty());
    REQUIRE(history.redo(rig.engine).ok());
    CHECK(rig.layers().at(0).at("text") == "NIGHT");
}

TEST_CASE("the words survive a save and a reopen, and a picker fades them", "[overlay-tool][api][looks][adr3393]") {
    Rig rig("save");
    const json made = rig.ok("overlay.text", {{"name", "title"}, {"text", "NIGHT"}, {"size", 0.15}, {"outlineWidth", 0.02}});
    const std::string opacity = made.at("layer").at("parameters").at("opacity").get<std::string>();
    rig.ok("look_picker.set", {{"name", "main"}, {"every", 30.0}, {"transition", 0.0}, {"start", {{"words", "gone"}}},
                               {"slots", {{{"name", "words"}, {"kind", "values"}, {"parameter", opacity},
                                           {"options", {{{"name", "there"}, {"value", 1.0}}, {{"name", "gone"}, {"value", 0.0}}}}}}}});
    rig.run(3);
    REQUIRE(rig.engine.layers().size() == 1);
    CHECK(rig.engine.layers().at(0)->resolvedOpacity() == Approx(0.0f));
    CHECK(rig.engine.params().find(opacity)->baseComponent(0) == Approx(1.0f));
    const json was = rig.layers();
    rig.ok("project.save", json::object());
    app::Engine again(app::EngineMode::Offline);
    REQUIRE(again.loadProject(rig.project).has_value());
    REQUIRE(again.layers().size() == 1);
    CHECK(again.layers().at(0)->madeBy == comp::kMadeByAssistant);
    CHECK(again.projectBlock("composition") == rig.engine.projectBlock("composition"));
    CHECK(again.lookPickers().spec("main") != nullptr);
}

TEST_CASE("a layer asked for by itself is not joined with the ones beside it", "[composition][adr3394]") {
    comp::LayerStack stack;
    std::vector<std::uint32_t> ids;
    for (int i = 0; i < 4; ++i) {
        ids.push_back(stack.addShape(comp::ShapeKind::Rectangle).id);
    }
    CHECK(stack.build({1920, 1080}, 0.0).draws.size() == 1);
    const auto& apart = stack.build({1920, 1080}, 0.0, [&](std::uint32_t id) { return id == ids[1] || id == ids[2]; });
    REQUIRE(apart.draws.size() == 4);
    CHECK(apart.draws[0].apart == 0);
    CHECK(apart.draws[1].apart == ids[1]);
    CHECK(apart.draws[2].apart == ids[2]);
    CHECK(apart.draws[3].apart == 0);
    CHECK(apart.drawnLayers == 4);
}
