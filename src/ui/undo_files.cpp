#include "ui/undo_files.hpp"

namespace avgen::ui {

namespace {

class Reader {
public:
    UndoFiles out;

    void read(const EditCommand& c) {
        for (const std::vector<NodeRecord>* nodes : {&c.added, &c.removed}) {
            for (const NodeRecord& n : *nodes) {
                add(n.document);
                if (n.held != nullptr) {
                    held(*n.held);
                }
            }
        }
        if (c.timeline != nullptr) {
            add(c.timeline->before.toJson());
            add(c.timeline->after.toJson());
            for (const auto* clips : {&c.timeline->clipsBefore, &c.timeline->clipsAfter}) {
                for (const audio::AudioClip& clip : *clips) {
                    name(clip.file.generic_string());
                }
            }
        }
        if (c.automation != nullptr) {
            add(c.automation->sourcesBefore);
            add(c.automation->sourcesAfter);
        }
        if (c.plans != nullptr) {
            for (const auto* plans : {&c.plans->before, &c.plans->after}) {
                for (const directing::Plan& p : *plans) {
                    add(p.toJson());
                }
            }
        }
        if (c.materialTextures != nullptr) {
            add(c.materialTextures->before);
            add(c.materialTextures->after);
        }
        if (c.effects != nullptr) {
            for (const auto* list : {&c.effects->before, &c.effects->after}) {
                for (const world::EffectInstance& e : *list) {
                    add(e.toJson());
                }
            }
        }
        if (c.blocks != nullptr) {
            all(c.blocks->before);
            all(c.blocks->after);
        }
        if (c.scene != nullptr) {
            all(c.scene->before);
            all(c.scene->after);
            all(c.scene->nodesBefore);
            all(c.scene->nodesAfter);
        }
        // Parameters, parents, heroes, cameras, lights, routes, staging and contact rules name no files.
    }

private:
    void add(const nlohmann::json& j) {
        if (!j.is_null() && !j.empty()) {
            out.texts.push_back(j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
        }
    }
    void name(const std::string& file) { add(nlohmann::json(std::vector<std::string>{file})); }
    void all(const std::map<std::string, nlohmann::json>& blocks) {
        for (const auto& [key, j] : blocks) {
            add(j);
        }
    }
    // A node that is out of the scene and in this step's hands: a deleted one, or an undone placement.
    void held(const scene::CompositionNode& n) {
        switch (n.kind) {
        case scene::NodeKind::Group:
        case scene::NodeKind::Gltf:
        case scene::NodeKind::Scene: break;
        default: out.whole = false; return; // a mesh source, a scatter or a height map can sit deep in its settings
        }
        name(n.asset.generic_string());
        for (const auto& t : n.materialTextures) {
            for (const std::string* s : {&t.baseColor, &t.normal, &t.orm, &t.occlusion, &t.roughness, &t.metallic, &t.emissive, &t.height}) {
                name(*s);
            }
        }
        add(n.waterMaterialsJson);
        add(n.keptKeys);
    }
};

} // namespace

UndoFiles undoFiles(const EditHistory& history) {
    Reader r;
    for (const EditHistory::Entry& e : history.undoEntries()) {
        r.read(*e.command);
    }
    for (const EditHistory::Entry& e : history.redoEntries()) {
        r.read(*e.command);
    }
    return std::move(r.out);
}

} // namespace avgen::ui
