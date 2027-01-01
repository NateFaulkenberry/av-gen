#include "ui/inspect/inspect_model.hpp"

#include "scene/scene_types.hpp"
#include "ui/session/tool_ids.gen.hpp"

#include <utility>

namespace avgen::ui::inspect {

using nlohmann::json;
namespace tool = session::tool;

namespace {

session::RevisionKey keyOf(const studio::StudioStore& store) {
    return session::RevisionKey{store.session.generation, store.session.revisions.project,
                                store.session.revisions.scene};
}

std::string errorText(const api::CallResult& r) {
    if (r.error) {
        return r.error->message;
    }
    return "the call failed";
}

} // namespace

InspectModel::InspectModel(session::SessionClient& client, studio::StudioStore& store)
    : client_(&client), store_(&store), cache_(client) {}

void InspectModel::resetForProject() {
    tree_ = OutlineTree{};
    summary_ = SceneSummary{};
    summaryBuilt_ = false;
    summaryPending_ = false;
    summaryError_.reset();
    summaryMemo_ = {};
    lightsMemo_ = {};
    lights_.clear();
    subject_ = {};
    nodeFacts_.reset();
    nodeError_.reset();
    nodeAsset_.reset();
    materials_.reset();
    drivenBy_.clear();
    drivenByKnown_ = false;
    probeCall_ = {};
    probe_.reset();
    probeNode_.clear();
    probeError_.clear();
    assetsWanted_ = true;
    assetsKnown_ = false;
    assetCall_ = {};
    assets_ = AssetList{};
    mainTrack_ = {};
    assetsError_.clear();
    assetDetail_.reset();
    assetDetailError_.reset();
    usedBy_ = UsedBy{};
    usedByPath_.clear();
    nodeMemo_ = nodeAssetMemo_ = materialsMemo_ = drivenMemo_ = assetDetailMemo_ = usedByMemo_ = stemsMemo_ = {};
    stems_.clear();
    stemsKnown_ = false;
    levels_.clear();
    found_.clear();
    foundFor_.clear();
    askedText_.clear();
    askedPrefix_ = '\0';
}

void InspectModel::update(Clock::time_point now, const Visible& visible) {
    if (store_->session.generation != generation_) {
        generation_ = store_->session.generation;
        resetForProject(); // the cache drops its own entries when the generation in its key moves
    }
    cache_.update(keyOf(*store_), now);
    if (!store_->session.projectOpen()) {
        return;
    }
    store_->syncSelection();
    updateOutline(visible);
    updateSubject(now, visible);
    updateAssets(now, visible);
    updateStems(now, visible);
    updateFind(now);
}

// ---- outline -----------------------------------------------------------------------------------------------------

void InspectModel::updateOutline(const Visible& visible) {
    // The inspector's header (name, kind, parent) comes from the summary too, so it is read for either surface.
    if (!visible.outline && !visible.inspector) {
        return;
    }
    const session::ReadCache::Read r = cache_.read(tool::scene_get_summary, json::object(), session::Refetch::OnScene);
    summaryPending_ = r.pending;
    summaryError_ = r.error;
    if (summaryMemo_.take(r, cache_.key())) {
        summary_ = parseSummary(*r.value);
        tree_.build(summary_.nodes);
        summaryBuilt_ = true;
    }
    const session::ReadCache::Read lights = cache_.read(tool::lighting_list, json::object(), session::Refetch::OnScene);
    if (lightsMemo_.take(lights, cache_.key())) {
        lights_.clear();
        if (auto it = lights.value->find("lights"); it != lights.value->end() && it->is_array()) {
            for (const json& l : *it) {
                if (!l.is_object()) {
                    continue;
                }
                LightRow row;
                if (auto n = l.find("name"); n != l.end() && n->is_string()) {
                    row.name = n->get<std::string>();
                }
                // lighting.list reports the type as PunctualLight::Type's number.
                if (auto t = l.find("type"); t != l.end()) {
                    if (t->is_string()) {
                        row.type = t->get<std::string>();
                    } else if (t->is_number_integer() && t->get<int>() >= 0 && t->get<int>() <= 6) {
                        row.type = scene::lightTypeName(static_cast<scene::PunctualLight::Type>(t->get<int>()));
                    }
                }
                row.derived = !l.contains("parameters"); // an ecology or rig light has no parameters of its own
                lights_.push_back(std::move(row));
            }
        }
    }
}

// ---- subject -----------------------------------------------------------------------------------------------------

void InspectModel::updateSubject(Clock::time_point now, const Visible& visible) {
    (void)now;
    const studio::InspectedSubject& subject = store_->workspace.project.subject;
    if (!(subject == subject_)) {
        subject_ = subject;
        nodeFacts_.reset();
        nodeError_.reset();
        nodeAsset_.reset();
        materials_.reset();
        drivenBy_.clear();
        drivenByKnown_ = false;
        assetDetail_.reset();
        assetDetailError_.reset();
        usedBy_ = UsedBy{};
        nodeMemo_ = nodeAssetMemo_ = materialsMemo_ = drivenMemo_ = assetDetailMemo_ = usedByMemo_ = {};
        if (subject.kind != studio::InspectedSubject::Kind::Scene || subject.ref.name != probeNode_) {
            probe_.reset();
            probeError_.clear();
            probeCall_ = {};
            probeNode_.clear();
        }
    }
    if (!visible.inspector) {
        return;
    }
    using Kind = studio::InspectedSubject::Kind;
    if (subject.kind == Kind::Scene && subject.ref.kind == SelectionRef::Kind::Node) {
        const session::ReadCache::Read r =
            cache_.read(tool::scene_get_node, json{{"name", subject.ref.name}}, session::Refetch::OnProject);
        nodePending_ = r.pending;
        nodeError_ = r.error;
        if (nodeMemo_.take(r, cache_.key())) {
            nodeFacts_ = parseNodeFacts(*r.value);
        }
        if (nodeFacts_ && !nodeFacts_->asset.empty()) {
            const session::ReadCache::Read a =
                cache_.read(tool::asset_get, json{{"id", nodeFacts_->asset}}, session::Refetch::OnScene);
            if (nodeAssetMemo_.take(a, cache_.key())) {
                nodeAsset_ = parseAssetDetail(*a.value);
            } else if (a.error && !nodeAsset_) {
                // Refused: the node's own path is still a fact, resolved as the scene names it.
                std::filesystem::path p(nodeFacts_->asset);
                if (p.is_relative()) {
                    p = std::filesystem::path(store_->session.project.folder) / p;
                }
                nodeAsset_ = assetDetailWithout(resolve(p).string(), nullptr, a.error->message);
            }
        }
        const session::ReadCache::Read m = cache_.read(
            tool::material_list, json{{"node", subject.ref.name}, {"limit", 40}}, session::Refetch::OnProject);
        if (materialsMemo_.take(m, cache_.key())) {
            materials_ = parseMaterials(*m.value);
        }
        // modulation.list's `target` is one exact path, and a node has many: the whole list, filtered here.
        const session::ReadCache::Read d =
            cache_.read(tool::modulation_list, json::object(), session::Refetch::OnProject);
        if (drivenMemo_.take(d, cache_.key())) {
            drivenBy_ = inspect::drivenBy(*d.value, "nodes/" + subject.ref.name + "/");
            drivenByKnown_ = true;
        }
    } else if (subject.kind == Kind::Asset) {
        const session::ReadCache::Read r =
            cache_.read(tool::asset_get, json{{"id", subject.id}}, session::Refetch::OnScene);
        assetDetailError_ = r.error;
        if (assetDetailMemo_.take(r, cache_.key())) {
            assetDetail_ = parseAssetDetail(*r.value);
        } else if (r.error && !assetDetail_) {
            assetDetail_ = assetDetailWithout(subject.id, assetsKnown_ ? &assets_ : nullptr, r.error->message);
        }
        // Used-by, the gated fallback (A3 4.6 rule 5): one document.get per scene revision, only while this detail is
        // open, never during a show. Replaced by `scene.find_nodes {asset}` when the engine has it (U-A3-1).
        if (store_->show.active) {
            usedBy_.heldForShow = true;
            usedBy_.pending = false;
        } else if (assetDetail_ && !assetDetail_->path.empty()) {
            usedBy_.heldForShow = false;
            const std::uint64_t before = cache_.fetches();
            const session::ReadCache::Read doc =
                cache_.read(tool::document_get, json{{"document", "scene"}}, session::Refetch::OnScene);
            if (cache_.fetches() != before) {
                ++documentReads_;
            }
            usedBy_.pending = doc.pending;
            usedBy_.error = doc.error ? doc.error->message : std::string{};
            const bool otherAsset = usedByPath_ != assetDetail_->path;
            if (otherAsset) {
                usedByMemo_ = {};
            }
            if (usedByMemo_.take(doc, cache_.key())) {
                const json* content = doc.value;
                if (auto it = doc.value->find("content"); it != doc.value->end()) {
                    content = &*it;
                }
                usedBy_.nodes = inspect::usedBy(*content, assetDetail_->path, store_->session.project.folder, resolve);
                usedBy_.known = true;
                usedByPath_ = assetDetail_->path;
            }
        }
    }
    if (probeCall_.valid() && probeCall_.done() && !probe_ && probeError_.empty()) {
        if (probeCall_.result().success) {
            probe_ = parseProbe(probeCall_.result().result);
        } else {
            probeError_ = errorText(probeCall_.result());
        }
    }
}

void InspectModel::requestProbe(const std::string& node, int width, int height) {
    probe_.reset();
    probeError_.clear();
    probeNode_ = node;
    json args{{"node", node}};
    if (width > 0 && height > 0) {
        args["width"] = width;
        args["height"] = height;
        args["aspect"] = static_cast<double>(width) / static_cast<double>(height);
    }
    probeCall_ = client_->call(tool::render_probe, std::move(args));
}

// ---- assets ------------------------------------------------------------------------------------------------------

void InspectModel::setAssetQuery(std::string query, Clock::time_point now) {
    if (query != assetQuery_) {
        assetQuery_ = std::move(query);
        assetQueryAt_ = now;
    }
}

void InspectModel::updateAssets(Clock::time_point now, const Visible& visible) {
    if (assetCall_.valid() && assetCall_.done()) {
        if (assetCall_.result().success) {
            assets_ = parseAssetList(assetCall_.result().result);
            assetsFor_ = assetQueryAsked_;
            assetsError_.clear();
        } else {
            assetsError_ = errorText(assetCall_.result());
        }
        assetsKnown_ = true;
        assetCall_ = {};
    }
    if (visible.assets) {
        const session::ReadCache::Read r =
            cache_.read(tool::sequence_get_state, json{{"limit", 1}}, session::Refetch::Watched);
        if (r.value != nullptr) {
            mainTrack_ = edit::parseMainTrack(*r.value);
        }
    }
    if (visible.assets &&
        (referencesFolder_ != store_->session.project.folder || now - referencesAt_ >= std::chrono::seconds(2))) {
        referencesFolder_ = store_->session.project.folder;
        referencesAt_ = now;
        references_ = listReferences(referencesFolder_, kAssetLimit);
    }
    if (!visible.assets || assetCall_.valid()) {
        return;
    }
    const bool queryMoved = assetQuery_ != assetQueryAsked_ && now - assetQueryAt_ >= kSearchDebounce;
    if (!assetsWanted_ && !queryMoved) {
        return;
    }
    assetsWanted_ = false;
    assetQueryAsked_ = assetQuery_;
    json args{{"limit", kAssetLimit}, {"source", "project"}}; // a project is self-contained: its own files only
    if (!assetQuery_.empty()) {
        args["query"] = assetQuery_;
    }
    assetCall_ = client_->call(tool::asset_list, std::move(args));
}

// ---- stems -------------------------------------------------------------------------------------------------------

void InspectModel::updateStems(Clock::time_point now, const Visible& visible) {
    if (!visible.stems && !visible.outline) {
        return;
    }
    const session::ReadCache::Read r = cache_.read(tool::audio_list_stems, json::object(), session::Refetch::OnProject);
    if (stemsMemo_.take(r, cache_.key())) {
        stems_ = parseStems(*r.value);
        stemsKnown_ = true;
    }
    if (levelsCall_.valid() && levelsCall_.done()) {
        if (levelsCall_.result().success) {
            levels_ = inspect::stemLevels(levelsCall_.result().result);
        }
        levelsCall_ = {};
    }
    // Live levels: 10 Hz while the Stems view is shown, and only when there are stems to show.
    if (visible.stems && !stems_.empty() && !levelsCall_.valid() && now - levelsAt_ >= kLevelsEvery) {
        levelsAt_ = now;
        levelsCall_ = client_->call(tool::signal_list, json{{"query", "stem."}, {"limit", 200}});
    }
}

// ---- Go to Anything --------------------------------------------------------------------------------------------

void InspectModel::find(char prefix, const std::string& text, Clock::time_point now) {
    if (prefix != findPrefix_ || text != findText_) {
        findPrefix_ = prefix;
        findText_ = text;
        findChangedAt_ = now;
    }
}

bool InspectModel::findPending() const {
    return (findCall_.valid() && findCall_.pending()) || findPrefix_ != askedPrefix_ || findText_ != askedText_;
}

void InspectModel::updateFind(Clock::time_point now) {
    if (findCall_.valid() && findCall_.done()) {
        if (findCall_.result().success) {
            const json& r = findCall_.result().result;
            found_ = foundPrefix_ == '@' ? foundNodes(r) : foundAssets(r);
            foundMatched_ = found_.size();
            if (foundPrefix_ == '@' && r.contains("matched") && r["matched"].is_number_unsigned()) {
                foundMatched_ = r["matched"].get<std::size_t>();
            }
        } else {
            found_.clear();
            foundMatched_ = 0;
        }
        findCall_ = {};
    }
    if (findCall_.valid() || (findPrefix_ != '@' && findPrefix_ != '#')) {
        return;
    }
    if ((findPrefix_ == askedPrefix_ && findText_ == askedText_) || now - findChangedAt_ < kSearchDebounce) {
        return;
    }
    askedPrefix_ = findPrefix_;
    askedText_ = findText_;
    foundPrefix_ = findPrefix_;
    foundFor_ = findText_;
    if (findPrefix_ == '@') {
        json args{{"limit", 50}};
        if (!findText_.empty()) {
            args["query"] = findText_;
        }
        findCall_ = client_->call(tool::scene_find_nodes, std::move(args));
    } else if (!findText_.empty()) { // the project's own files, which is what Inspect can show (ADR-3442)
        findCall_ = client_->call(tool::asset_list, json{{"query", findText_}, {"source", "project"}, {"limit", 50}});
    } else {
        found_.clear();
        foundMatched_ = 0;
    }
}

} // namespace avgen::ui::inspect
