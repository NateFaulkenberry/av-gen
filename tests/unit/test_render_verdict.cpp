// Final, or a Preview and why (ADR-3448): decided from the facts a render's record holds.

#include "api/render_verdict.hpp"
#include "app/missing_history.hpp"
#include "support/temp_dir.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace avgen;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {

// A full render of a 1920x1080 project.
json full() {
    return json{{"tool", "render.capture"},
                {"state", "succeeded"},
                {"request", json{{"start", 4.0}, {"end", 4.04}, {"width", 1920}, {"height", 1080}, {"format", "png"}, {"pathtrace", nullptr}}},
                {"provenance", json{{"project", json{{"file", "/show/show.json"}}},
                                    {"render", json{{"view", "full"},
                                                    {"tier", "offline"},
                                                    {"projectTier", "offline"},
                                                    {"projectSize", json{{"width", 1920}, {"height", 1080}}}}}}},
                {"preRoll", json{{"frames", 40}, {"seconds", 1.0}}},
                {"missing", json::array()}};
}

using Reasons = std::vector<std::string>;

} // namespace

TEST_CASE("A render is Final only when nothing the scene has was left out", "[api][verdict]") {
    CHECK(api::renderVerdict(full()) == api::RenderVerdict{true, {}});
    CHECK(api::verdictLabel(api::renderVerdict(full())) == "Final");

    json r = full();
    r["provenance"]["render"]["tier"] = "realtime";
    CHECK(api::renderVerdict(r) == api::RenderVerdict{false, {"lower quality"}});
    r["provenance"]["render"]["projectTier"] = "realtime"; // the quality the project itself is rendered at
    CHECK(api::renderVerdict(r).final == true);
    r["provenance"]["render"]["tier"] = "high"; // and better than it
    CHECK(api::renderVerdict(r).final == true);

    r = full();
    r["request"]["width"] = 160;
    r["request"]["height"] = 90;
    CHECK(api::verdictLabel(api::renderVerdict(r)) == "Preview: small picture");
    r["request"]["width"] = 960; // half each way is enough
    r["request"]["height"] = 540;
    CHECK(api::renderVerdict(r).final == true);
    r["request"]["height"] = 539;
    CHECK(api::renderVerdict(r).final == false);

    r = full();
    r["provenance"]["render"]["view"] = "draft";
    CHECK(api::verdictLabel(api::renderVerdict(r)) == "Preview: Draft view");

    r = full();
    r["request"]["pathtrace"] = json{{"samples", 4}};
    r["provenance"]["render"]["projectSamples"] = 32;
    CHECK(api::renderVerdict(r).reasons == Reasons{"lower quality"});

    r = full();
    r["state"] = "cancelled";
    CHECK(api::renderVerdict(r).reasons == Reasons{"not finished"});
    r = full();
    r["tool"] = "rehearsal.run";
    CHECK(api::renderVerdict(r).reasons == Reasons{"test picture"});
}

TEST_CASE("A skipped history counts only for what the scene has, and names it", "[api][verdict]") {
    json r = full();
    r["preRoll"] = "skipped";
    CHECK(api::renderVerdict(r).final == true); // nothing in it needed the frames before
    r["missing"] = {"mist"};
    CHECK(api::verdictLabel(api::renderVerdict(r)) == "Preview: mist not fully formed");
    r["missing"] = {"clouds", "mist", "motion blur"};
    CHECK(api::renderVerdict(r).reasons == Reasons{"clouds and mist not fully formed", "no motion blur"});
    r["missing"] = {"clouds", "mist", "rain", "particles"};
    CHECK(api::renderVerdict(r).reasons == Reasons{"clouds, mist and other effects not fully formed"});
    // Every reason, in one line.
    r["missing"] = {"mist"};
    r["provenance"]["render"]["tier"] = "preview";
    r["request"]["width"] = 160;
    CHECK(api::verdictLabel(api::renderVerdict(r)) == "Preview: lower quality, mist not fully formed, small picture");
}

TEST_CASE("An older record that does not say enough gets no label", "[api][verdict]") {
    json old = full(); // as they were written: a skipped pre-roll was not said, nor what the project asked for
    old.erase("preRoll");
    old.erase("missing");
    old["provenance"]["render"].erase("projectTier");
    old["provenance"]["render"].erase("projectSize");
    old["provenance"]["render"]["final"] = true;
    CHECK(api::renderVerdict(old) == api::RenderVerdict{});
    CHECK(api::verdictLabel(api::renderVerdict(old)).empty());
    old["provenance"]["render"]["view"] = "draft"; // what it does say still counts
    CHECK(api::renderVerdict(old).reasons == Reasons{"Draft view"});
    CHECK(api::renderVerdict(json(nullptr)) == api::RenderVerdict{});
    CHECK(api::renderVerdict(json::object()) == api::RenderVerdict{});
    // One fact short is not Final either.
    for (const char* gone : {"projectTier", "projectSize", "tier", "view"}) {
        json r = full();
        r["provenance"]["render"].erase(gone);
        INFO(gone);
        CHECK_FALSE(api::renderVerdict(r).final.has_value());
    }
    json r = full();
    r["preRoll"] = "skipped";
    r.erase("missing");
    CHECK_FALSE(api::renderVerdict(r).final.has_value());
}

TEST_CASE("A Preview says the call that renders it in full", "[api][verdict]") {
    CHECK(api::fullRenderCall(full(), "/show/renders/a.png").is_null());
    json r = full();
    r["provenance"]["render"]["tier"] = "realtime";
    json call = api::fullRenderCall(r, "/show/renders/a.png");
    CHECK(call == json{{"tool", "render.capture"}, {"arguments", {{"sameAs", "renders/a.png"}, {"path", "renders/a-full.png"}}}});
    CHECK(api::verdictLine(api::renderVerdict(r), call).starts_with("Preview: lower quality. Before you show it to the person"));

    r["tool"] = "render.start";
    r["request"]["format"] = "video";
    call = api::fullRenderCall(r, "/show/renders/a.mp4");
    CHECK(call["arguments"] == json{{"sameAs", "renders/a.mp4"}, {"path", "renders/a-full.mp4"}, {"output", "video"}});
    r["provenance"]["take"] = json{{"name", "take-2"}, {"offsetMs", 12.0}};
    call = api::fullRenderCall(r, "/show/renders/a.mp4");
    CHECK(call["arguments"] == json{{"take", "take-2"}, {"offsetMs", 12.0}, {"range", "4:4.04"}, {"path", "renders/a-full.mp4"}, {"output", "video"}});
    r["tool"] = "rehearsal.run";
    CHECK(api::fullRenderCall(r, "/show/renders/a.png").is_null());
}

TEST_CASE("A rendered file's record is the one that names it", "[api][verdict]") {
    const fs::path dir = testsupport::processTempDir() / "render_verdict_record";
    fs::remove_all(dir);
    fs::create_directories(dir / "seq");
    const auto write = [](const fs::path& at, const char* id, json outputs) {
        std::ofstream(at) << json{{"format", "avgen-render"}, {"id", id}, {"outputs", std::move(outputs)}}.dump();
    };
    write(dir / "a.png.avgen-render.json", "still", json::array({{{"path", "a.png"}}}));
    write(dir / "seq" / "avgen-render.json", "seq", json::array({{{"path", "frame_000000.png"}, {"frame", 0}}}));
    CHECK(api::renderRecordOf(dir / "a.png").value("id", "") == "still");
    CHECK(api::renderRecordOf(dir / "seq").value("id", "") == "seq");
    CHECK(api::renderRecordOf(dir / "seq" / "").value("id", "") == "seq");
    CHECK(api::renderRecordOf(dir / "seq" / "frame_000000.png").value("id", "") == "seq");
    CHECK(api::renderRecordOf(dir / "seq" / "another.png").is_null());
    CHECK(api::renderRecordOf(dir / "b.png").is_null());
}

TEST_CASE("What a skipped history leaves out is named from what the scene has", "[api][verdict]") {
    CHECK(app::particleWord("valley_mist") == "mist");
    CHECK(app::particleWord("RiverSpray2") == "spray");
    CHECK(app::particleWord("ember") == "embers");
    CHECK(app::particleWord("fire-smoke") == "smoke");
    CHECK(app::particleWord("mistletoe") == "particles");
    CHECK(app::particleWord("") == "particles");
    CHECK(app::missingFrom({}).empty());
    CHECK(app::missingFrom({.clouds = true, .frames = true, .particles = {"sys1", "mist_a", "mist_b"}, .motionBlur = true}) ==
          Reasons{"clouds", "frame effects", "mist", "particles", "motion blur"});
}
