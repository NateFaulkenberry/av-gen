// ADR-2200: the Draft view's vocabulary and the offline promise. Every heavy feature's declaration is checked on a
// live renderer (tests/rendering/test_draft_view_gpu.cpp, A7b): the renderers' headers need the GPU headers.

#include "rendering/draft.hpp"
#include "app/render_settings.hpp"
#include "rendering/quality_policy.hpp"

#include <catch2/catch_test_macros.hpp>

using namespace avgen::rendering;

TEST_CASE("view modes and treatments round-trip their names", "[draft][adr2200]") {
    for (const auto m : {ViewMode::Full, ViewMode::Draft}) {
        CHECK(viewModeFromName(viewModeName(m)) == m);
    }
    for (const auto t : {DraftTreatment::Full, DraftTreatment::Reduced, DraftTreatment::StandIn, DraftTreatment::Hidden}) {
        CHECK(draftTreatmentFromName(draftTreatmentName(t)) == t);
    }
    CHECK_FALSE(viewModeFromName("preview").has_value()); // the tier's name is not a view
    CHECK_FALSE(viewModeFromName("editor").has_value());
    CHECK_FALSE(draftTreatmentFromName("off").has_value());
}

TEST_CASE("a treatment resolves to Full in Full, to a supported override, else to the default", "[draft][adr2200]") {
    const DraftDeclaration d{"volume", "Volumetric fog", DraftTreatment::Reduced, "height fog only",
                             static_cast<std::uint8_t>(draftBit(DraftTreatment::Full) | draftBit(DraftTreatment::Reduced) |
                                                       draftBit(DraftTreatment::StandIn))};
    REQUIRE(d.valid());
    DraftRequest r;
    CHECK(resolveDraftTreatment(d, r) == DraftTreatment::Full);
    r.overrides = {{"volume", DraftTreatment::StandIn}};
    CHECK(resolveDraftTreatment(d, r) == DraftTreatment::Full); // overrides never act in Full
    r.mode = ViewMode::Draft;
    CHECK(resolveDraftTreatment(d, r) == DraftTreatment::StandIn);
    r.overrides = {{"volume", DraftTreatment::Hidden}}; // not implemented: the default stands
    CHECK(resolveDraftTreatment(d, r) == DraftTreatment::Reduced);
    r.overrides = {{"clouds", DraftTreatment::Full}};   // another feature's override
    CHECK(resolveDraftTreatment(d, r) == DraftTreatment::Reduced);
}

TEST_CASE("a layer turned off for looking resolves to Hidden in either view, if the feature can be hidden", "[draft][layers]") {
    const DraftDeclaration hideable{"clouds", "Cloud layer", DraftTreatment::Reduced, "flat",
                                    static_cast<std::uint8_t>(draftBit(DraftTreatment::Full) | draftBit(DraftTreatment::Reduced) |
                                                              draftBit(DraftTreatment::Hidden))};
    const DraftDeclaration fixed{"crowd", "Crowd", DraftTreatment::Reduced, "fewer",
                                 static_cast<std::uint8_t>(draftBit(DraftTreatment::Full) | draftBit(DraftTreatment::Reduced))};
    DraftRequest r;
    CHECK(resolveDraftTreatment(hideable, r) == DraftTreatment::Full);
    r.hidden = {"clouds", "crowd"};
    CHECK(resolveDraftTreatment(hideable, r) == DraftTreatment::Hidden); // Full view: still hidden, no Draft needed
    CHECK(resolveDraftTreatment(fixed, r) == DraftTreatment::Full);      // cannot be hidden: untouched
    r.mode = ViewMode::Draft;
    CHECK(resolveDraftTreatment(hideable, r) == DraftTreatment::Hidden);
    CHECK(resolveDraftTreatment(fixed, r) == DraftTreatment::Reduced);
}

TEST_CASE("a malformed declaration is invalid", "[draft][adr2200]") {
    CHECK_FALSE(DraftDeclaration{"", "X", DraftTreatment::Full, "", draftBit(DraftTreatment::Full)}.valid());
    CHECK_FALSE(DraftDeclaration{"x", "", DraftTreatment::Full, "", draftBit(DraftTreatment::Full)}.valid());
    CHECK_FALSE(DraftDeclaration{"x", "X", DraftTreatment::Hidden, "", draftBit(DraftTreatment::Full)}.valid());
    CHECK_FALSE(DraftDeclaration{"x", "X", DraftTreatment::Full, "", draftBit(DraftTreatment::Hidden)}.valid());
    // a StandIn offered with nothing named to stand in
    CHECK_FALSE(DraftDeclaration{"x", "X", DraftTreatment::StandIn, "",
                                 static_cast<std::uint8_t>(draftBit(DraftTreatment::Full) | draftBit(DraftTreatment::StandIn))}
                    .valid());
}

TEST_CASE("the offline policy is uncompromised only in the Full view", "[draft][adr2200]") {
    QualityPolicy p = QualityPolicy::forTier(QualityTier::Offline);
    CHECK(p.view == ViewMode::Full);
    CHECK(p.assertOfflineIsUncompromised());
    p.view = ViewMode::Draft;
    CHECK_FALSE(p.assertOfflineIsUncompromised());
    QualityPolicy live = QualityPolicy::forTier(QualityTier::Realtime);
    live.view = ViewMode::Draft; // the predicate speaks only about Offline
    CHECK(live.assertOfflineIsUncompromised());
}

TEST_CASE("the Preview tier no longer answers to 'editor'", "[draft][adr2205]") {
    QualityTier t = QualityTier::High;
    CHECK_FALSE(qualityTierFromName("editor", t));
    CHECK(t == QualityTier::High); // untouched on a refusal
    CHECK(qualityTierFromName("preview", t));
    CHECK(t == QualityTier::Preview);
}

TEST_CASE("a render is Full unless its request names Draft", "[draft][adr2206]") {
    avgen::app::RenderSettings settings;
    CHECK(settings.view == ViewMode::Full);
    CHECK(settings.camera.film());
}

// ---- ADR-2203: the project's editor.draft block ---------------------------------------------------------------
#include "app/engine.hpp"
#include "support/temp_dir.hpp"

#include <fstream>
#include <nlohmann/json.hpp>

TEST_CASE("editor.draft: parsed with one warning per bad entry, kept out of a default project, and round-tripped",
          "[draft][adr2203]") {
    namespace fs = std::filesystem;
    const fs::path dir = avgen::testsupport::processTempDir() / "editor_draft_block";
    fs::remove_all(dir);
    fs::create_directories(dir);
    // a default project writes no block
    {
        avgen::app::Engine engine(avgen::app::EngineMode::Offline);
        REQUIRE(engine.saveProject(dir / "plain.json").has_value());
        std::ifstream in(dir / "plain.json");
        CHECK_FALSE(nlohmann::json::parse(in).contains("editor"));
    }
    // a block with one good entry and three bad ones
    {
        avgen::app::Engine engine(avgen::app::EngineMode::Offline);
        REQUIRE(engine.saveProject(dir / "p.json").has_value());
        std::ifstream in(dir / "p.json");
        nlohmann::json doc = nlohmann::json::parse(in);
        doc["editor"] = {{"draft",
                          {{"features", {{"clouds", "standin"}, {"nosuch", "hidden"}, {"crowd", "sideways"}}},
                           {"clock", "melted"}}}};
        std::ofstream(dir / "p.json") << doc.dump(2);
    }
    avgen::app::Engine loaded(avgen::app::EngineMode::Offline);
    REQUIRE(loaded.loadProject(dir / "p.json").has_value());
    const auto& w = loaded.projectWarnings();
    const auto count = [&](std::string_view needle) {
        return std::count_if(w.begin(), w.end(), [&](const std::string& m) { return m.find(needle) != std::string::npos; });
    };
    CHECK(count("editor.draft: 'nosuch'") == 1);
    CHECK(count("editor.draft.features.crowd") == 1);
    CHECK(count("editor.draft.clock") == 1);
    REQUIRE(loaded.editorDraft().features.size() == 1);
    CHECK(loaded.editorDraft().features[0].first == "clouds");
    CHECK(loaded.editorDraft().features[0].second == DraftTreatment::StandIn);
    CHECK_FALSE(loaded.editorDraft().frozenClock.has_value());

    // round trip: what is kept is written back, the bad entries are not
    avgen::rendering::EditorDraft d = loaded.editorDraft();
    d.frozenClock = false;
    loaded.setEditorDraft(d);
    REQUIRE(loaded.saveProject(dir / "q.json").has_value());
    avgen::app::Engine again(avgen::app::EngineMode::Offline);
    REQUIRE(again.loadProject(dir / "q.json").has_value());
    CHECK(again.editorDraft() == d);
    CHECK(again.projectWarnings().empty());
    fs::remove_all(dir);
}
