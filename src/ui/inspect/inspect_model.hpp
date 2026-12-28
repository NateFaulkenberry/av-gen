#pragma once

// Inspect's reads (ADR-2365..2368; plan sections 5.3 and 8, A3 section 4.6). ImGui-free: the panels draw from it, the
// call-counting test drives it frame by frame against a real Session.
//
// The rules it keeps (A3 4.6, testable):
//   1. Per frame, no Session read. A read is answered from the revision-keyed cache (session/read_cache.hpp); the only
//      per-frame Session call in Studio is the poller's `session.info`.
//   2. Structure (`scene.get_summary`, `lighting.list`) is refetched only when `revisions.scene` moves or another
//      project opens. Values (`scene.get_node`, `material.list`, `modulation.list` for the subject, `audio.list_stems`)
//      only when `revisions.project` moves, debounced 250 ms, and only for what is being inspected or shown.
//   3. `document.get` (the used-by fallback) runs once per scene revision, only while an asset detail is open, and
//      never during a show.
//   4. `render.probe` only on request. Stem levels (`signal.list`) at 10 Hz, only while the Stems view is shown.
//   5. The asset list on another project, on a search change (debounced) and on Refresh; never on a click.
// Nothing here writes: every tool it names is a read.

#include "ui/edit/audio_logic.hpp"
#include "ui/inspect/inspect_logic.hpp"
#include "ui/session/read_cache.hpp"
#include "ui/session/session_client.hpp"
#include "ui/studio/store.hpp"

#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace avgen::ui::inspect {

using Clock = std::chrono::steady_clock;

// What is on screen this frame: a surface not drawn reads nothing.
struct Visible {
    bool outline = false;
    bool inspector = false;
    bool assets = false;
    bool stems = false;
};

class InspectModel {
public:
    static constexpr std::size_t kAssetLimit = 5000; // asset.list's cap for source=project
    static constexpr std::chrono::milliseconds kSearchDebounce{150};
    static constexpr std::chrono::milliseconds kLevelsEvery{100};

    InspectModel(session::SessionClient& client, studio::StudioStore& store);

    // Once a frame, before the panels draw. Moves the cache to the store's revisions and keeps the reads current for
    // what `visible` says is shown.
    void update(Clock::time_point now, const Visible& visible);

    // ---- the outline ----
    [[nodiscard]] const OutlineTree& tree() const { return tree_; }
    [[nodiscard]] bool summaryKnown() const { return summaryBuilt_; }
    [[nodiscard]] bool summaryPending() const { return summaryPending_; }
    [[nodiscard]] const std::optional<ai::ToolError>& summaryError() const { return summaryError_; }
    [[nodiscard]] const SceneSummary& summary() const { return summary_; }
    // `lighting.list`: the scene's lights, as {name, type, derived}.
    struct LightRow {
        std::string name;
        std::string type;
        bool derived = false; // ecology or rig light: shown, read-only, not selectable
    };
    [[nodiscard]] const std::vector<LightRow>& lights() const { return lights_; }

    // ---- the inspector (for the store's subject) ----
    [[nodiscard]] const std::optional<NodeFacts>& nodeFacts() const { return nodeFacts_; }
    [[nodiscard]] bool nodeFactsPending() const { return nodePending_; }
    [[nodiscard]] const std::optional<ai::ToolError>& nodeError() const { return nodeError_; }
    [[nodiscard]] const std::optional<AssetDetail>& nodeAsset() const { return nodeAsset_; }
    [[nodiscard]] const std::optional<MaterialFacts>& materials() const { return materials_; }
    [[nodiscard]] const std::vector<DrivenBy>& drivenBy() const { return drivenBy_; }
    [[nodiscard]] bool drivenByKnown() const { return drivenByKnown_; }

    // "Where in frame?": one `render.probe {node}` now; the answer stays until the subject changes.
    void requestProbe(const std::string& node, int width, int height);
    [[nodiscard]] const std::optional<ProbeFacts>& probe() const { return probe_; }
    [[nodiscard]] const std::string& probeNode() const { return probeNode_; }
    [[nodiscard]] bool probePending() const { return probeCall_.valid() && probeCall_.pending(); }
    [[nodiscard]] const std::string& probeError() const { return probeError_; }

    // ---- assets ----
    void setAssetQuery(std::string query, Clock::time_point now);
    [[nodiscard]] const std::string& assetQuery() const { return assetQuery_; }
    // The query the listed assets answer (they answer `assetQuery()` once this equals it and nothing is pending).
    [[nodiscard]] const std::string& assetsFor() const { return assetsFor_; }
    void refreshAssets() {
        assetsWanted_ = true;
        referencesAt_ = {};
    }
    // The project's references/ folder, re-read about every two seconds while the Assets tab is shown.
    [[nodiscard]] const std::vector<AssetRow>& references() const { return references_; }
    [[nodiscard]] const AssetList& assets() const { return assets_; }
    // The project's main track, which lives outside assets/ and so is in no asset listing.
    [[nodiscard]] const edit::MainTrack& mainTrack() const { return mainTrack_; }
    [[nodiscard]] bool assetsPending() const { return assetCall_.valid() && assetCall_.pending(); }
    [[nodiscard]] bool assetsKnown() const { return assetsKnown_; }
    [[nodiscard]] const std::string& assetsError() const { return assetsError_; }
    // The asset subject's detail (`asset.get`) and its users (the used-by fallback).
    [[nodiscard]] const std::optional<AssetDetail>& assetDetail() const { return assetDetail_; }
    [[nodiscard]] const std::optional<ai::ToolError>& assetDetailError() const { return assetDetailError_; }
    struct UsedBy {
        bool known = false;
        bool pending = false;
        bool heldForShow = false; // a show is active: the whole-document read is not made
        std::vector<std::string> nodes;
        std::string error;
    };
    [[nodiscard]] const UsedBy& usedBy() const { return usedBy_; }

    // ---- stems ----
    [[nodiscard]] const std::vector<StemFacts>& stems() const { return stems_; }
    [[nodiscard]] bool stemsKnown() const { return stemsKnown_; }
    [[nodiscard]] const std::map<std::string, double, std::less<>>& stemLevels() const { return levels_; }

    // ---- Go to Anything (@ nodes, # assets) ----
    // Asked every frame the palette shows a `@` or `#` query; the call goes out once the text has been still for
    // kSearchDebounce, and only when it changed.
    void find(char prefix, const std::string& text, Clock::time_point now);
    [[nodiscard]] const std::vector<FoundItem>& found() const { return found_; }
    [[nodiscard]] bool findPending() const;
    [[nodiscard]] char foundPrefix() const { return foundPrefix_; }
    [[nodiscard]] const std::string& foundFor() const { return foundFor_; }
    [[nodiscard]] std::size_t foundMatched() const { return foundMatched_; }

    // For tests and the gate log.
    [[nodiscard]] session::ReadCache& cache() { return cache_; }
    [[nodiscard]] std::uint64_t documentReads() const { return documentReads_; }

    // Resolves paths for used-by (weakly canonical in the app; tests may pass lexicallyNormal).
    PathResolver resolve = &weaklyCanonical;

private:
    // Whether a cached read holds an answer not yet parsed: a different value object, or a fresh answer for revisions
    // the last parse was not for. Parsing happens on a revision move, never every frame.
    struct Memo {
        const nlohmann::json* from = nullptr;
        std::optional<session::RevisionKey> key;
        bool take(const session::ReadCache::Read& r, const session::RevisionKey& now) {
            if (r.value == nullptr || (r.value == from && (!r.fresh || key == now))) {
                return false;
            }
            from = r.value;
            key = r.fresh ? std::optional<session::RevisionKey>(now) : std::nullopt;
            return true;
        }
    };

    void updateOutline(const Visible& visible);
    void updateSubject(Clock::time_point now, const Visible& visible);
    void updateAssets(Clock::time_point now, const Visible& visible);
    void updateStems(Clock::time_point now, const Visible& visible);
    void updateFind(Clock::time_point now);
    void resetForProject();

    session::SessionClient* client_;
    studio::StudioStore* store_;
    session::ReadCache cache_;
    std::uint64_t generation_ = 0;

    // outline
    OutlineTree tree_;
    SceneSummary summary_;
    bool summaryBuilt_ = false;
    bool summaryPending_ = false;
    std::optional<ai::ToolError> summaryError_;
    Memo summaryMemo_;
    Memo lightsMemo_;
    std::vector<LightRow> lights_;

    // subject
    studio::InspectedSubject subject_;
    std::optional<NodeFacts> nodeFacts_;
    bool nodePending_ = false;
    std::optional<ai::ToolError> nodeError_;
    std::optional<AssetDetail> nodeAsset_;
    std::optional<MaterialFacts> materials_;
    std::vector<DrivenBy> drivenBy_;
    bool drivenByKnown_ = false;
    Memo nodeMemo_, nodeAssetMemo_, materialsMemo_, drivenMemo_, assetDetailMemo_, usedByMemo_, stemsMemo_;
    session::CallHandle probeCall_;
    std::optional<ProbeFacts> probe_;
    std::string probeNode_;
    std::string probeError_;

    // assets
    std::string assetQuery_;
    std::string assetQueryAsked_;
    std::string assetsFor_;
    Clock::time_point assetQueryAt_{};
    bool assetsWanted_ = true;
    bool assetsKnown_ = false;
    session::CallHandle assetCall_;
    AssetList assets_;
    std::vector<AssetRow> references_;
    edit::MainTrack mainTrack_;
    std::string referencesFolder_;
    Clock::time_point referencesAt_{};
    std::string assetsError_;
    std::optional<AssetDetail> assetDetail_;
    std::optional<ai::ToolError> assetDetailError_;
    UsedBy usedBy_;
    std::string usedByPath_;
    std::uint64_t documentReads_ = 0;

    // stems
    std::vector<StemFacts> stems_;
    bool stemsKnown_ = false;
    std::map<std::string, double, std::less<>> levels_;
    session::CallHandle levelsCall_;
    Clock::time_point levelsAt_{};

    // find
    char findPrefix_ = '\0';
    std::string findText_;
    Clock::time_point findChangedAt_{};
    char askedPrefix_ = '\0';
    std::string askedText_;
    session::CallHandle findCall_;
    std::vector<FoundItem> found_;
    char foundPrefix_ = '\0';
    std::string foundFor_;
    std::size_t foundMatched_ = 0;
};

} // namespace avgen::ui::inspect
