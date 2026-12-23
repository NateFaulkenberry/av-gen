#include "ui/edit/effects_logic.hpp"

#include "ui/effects_panel_logic.hpp"
#include "world/effects/effect_stack.hpp"

#include <fmt/format.h>

#include <algorithm>

namespace avgen::ui::edit {

using nlohmann::json;

EffectsParsed parseEffects(const json& content) {
    EffectsParsed out;
    const auto it = content.find("effects");
    if (it == content.end() || !it->is_array()) {
        return out;
    }
    out.raw = *it;
    for (const json& item : *it) {
        if (auto one = world::EffectInstance::fromJson(item)) {
            out.list.push_back(std::move(*one));
        }
    }
    return out;
}

std::optional<world::EffectOwner> effectOwnerOf(const Owner& subject) {
    switch (subject.kind) {
    case OwnerKind::Environment: return world::EffectOwner::world();
    case OwnerKind::Node: return world::EffectOwner::entity(subject.name);
    case OwnerKind::Light: return world::EffectOwner::light(subject.name);
    case OwnerKind::Camera: return world::EffectOwner::camera();
    case OwnerKind::None: break;
    }
    return std::nullopt;
}

bool ownedBy(const world::EffectInstance& effect, const world::EffectOwner& owner) {
    const world::EffectOwner& have = effect.owner;
    if (have.kind != owner.kind) {
        return false;
    }
    switch (owner.kind) {
    case world::EffectTarget::World: return true;
    case world::EffectTarget::Camera: return owner.name.empty() || have.name == owner.name;
    case world::EffectTarget::Light: return have.name == owner.name || lightIdOf(have.name) == lightIdOf(owner.name);
    case world::EffectTarget::Entity: return have.name == owner.name;
    }
    return false;
}

namespace {

std::vector<std::size_t> indicesOf(const EffectsParsed& parsed, const world::EffectOwner& owner) {
    std::vector<std::size_t> idx;
    for (std::size_t i = 0; i < parsed.list.size(); ++i) {
        if (ownedBy(parsed.list[i], owner)) {
            idx.push_back(i);
        }
    }
    std::stable_sort(idx.begin(), idx.end(), [&](std::size_t a, std::size_t b) { return parsed.list[a].order < parsed.list[b].order; });
    return idx;
}

std::string kindName(const world::EffectInstance& e) {
    const world::EffectSchema* schema = world::effectSchema(e);
    return schema != nullptr && schema->displayName[0] != 0 ? schema->displayName : "Effect";
}

} // namespace

std::vector<EffectEntry> stackOf(const EffectsParsed& parsed, const world::EffectOwner& owner) {
    std::vector<EffectEntry> out;
    const std::vector<std::size_t> idx = indicesOf(parsed, owner);
    for (std::size_t n = 0; n < idx.size(); ++n) {
        const world::EffectInstance& e = parsed.list[idx[n]];
        out.push_back({e.id, e.name.empty() ? kindName(e) : e.name, kindName(e), e.enabled, n > 0, n + 1 < idx.size()});
    }
    return out;
}

std::vector<EffectRow> effectRows(const world::EffectInstance& effect) {
    std::vector<EffectRow> out;
    const std::string prefix = "fx/" + effect.id + "/";
    out.push_back({prefix + "enabled", "Enabled", ""});
    const world::EffectSchema* schema = world::effectSchema(effect);
    if (schema == nullptr) {
        return out;
    }
    const CardRows rows = effectCardRows(*schema, effect);
    for (const world::EffectField* f : rows.main) {
        out.push_back({prefix + f->leaf, f->label, f->tip});
    }
    for (const world::EffectField* f : rows.timing) {
        out.push_back({prefix + f->leaf, f->label, f->tip});
    }
    return out;
}

std::vector<EffectTextRow> effectTextRows(const world::EffectInstance& effect) {
    std::vector<EffectTextRow> out;
    const world::EffectSchema* schema = world::effectSchema(effect);
    if (schema == nullptr) {
        return out;
    }
    for (const world::EffectTextField& row : schema->texts) {
        out.push_back({row.leaf, row.label, row.tip, effect.values.getText(std::string(schema->key) + "/" + row.leaf)});
    }
    return out;
}

namespace {
void collectGridFields(const json* nodes, std::vector<std::string>& out) {
    if (nodes == nullptr || !nodes->is_array()) {
        return;
    }
    for (const json& n : *nodes) {
        if (!n.is_object() || n.value("kind", std::string()) != "field" || !n.contains("field") ||
            !n.at("field").is_object() || n.at("field").value("kind", std::string()) != "grid" ||
            !n.contains("name") || !n.at("name").is_string()) {
            continue;
        }
        const std::string name = n.at("name").get<std::string>();
        if (std::find(out.begin(), out.end(), name) == out.end()) {
            out.push_back(name);
        }
    }
}
} // namespace

std::vector<std::string> gridFieldNames(const json* sceneContent, const json* projectContent) {
    std::vector<std::string> out;
    if (sceneContent != nullptr && sceneContent->is_object() && sceneContent->contains("nodes")) {
        collectGridFields(&sceneContent->at("nodes"), out);
    }
    if (projectContent != nullptr && projectContent->is_object() && projectContent->contains("sceneNodes") &&
        projectContent->at("sceneNodes").is_object() && projectContent->at("sceneNodes").contains("added")) {
        collectGridFields(&projectContent->at("sceneNodes").at("added"), out);
    }
    return out;
}

std::string ownerPhrase(const world::EffectOwner& owner) {
    switch (owner.kind) {
    case world::EffectTarget::World: return "the World";
    case world::EffectTarget::Camera: return owner.name.empty() ? "the camera" : "camera " + owner.name;
    case world::EffectTarget::Light: return "light " + owner.name;
    case world::EffectTarget::Entity: return owner.name;
    }
    return owner.name;
}

namespace {

EffectPatch wholeBlock(const EffectsParsed& parsed, const std::vector<world::EffectInstance>& next, std::string label) {
    EffectPatch p;
    p.label = std::move(label);
    json list = json::array();
    for (const world::EffectInstance& e : next) {
        list.push_back(e.toJson());
    }
    p.ops = json::array({json{{"op", "test"}, {"path", "/effects"}, {"value", parsed.raw}},
                         json{{"op", "replace"}, {"path", "/effects"}, {"value", std::move(list)}}});
    return p;
}

EffectPatch refused(std::string why) {
    EffectPatch p;
    p.error = std::move(why);
    return p;
}

} // namespace

EffectPatch addEffectPatch(const EffectsParsed& parsed, const world::EffectOwner& owner, world::EffectKind kind) {
    std::vector<world::EffectInstance> next = parsed.list;
    auto id = world::addEffect(next, owner, kind);
    if (!id) {
        return refused(id.error().message);
    }
    const world::EffectSchema* schema = world::effectSchema(kind);
    EffectPatch p = wholeBlock(parsed, next, fmt::format("Add the {} effect to {}", schema != nullptr ? schema->displayName : "new", ownerPhrase(owner)));
    p.id = *id;
    return p;
}

EffectPatch removeEffectPatch(const EffectsParsed& parsed, const std::string& id) {
    const std::size_t at = world::findEffect(parsed.list, id);
    if (at >= parsed.list.size()) {
        return refused("That effect is no longer in the project.");
    }
    const std::string name = parsed.list[at].name.empty() ? kindName(parsed.list[at]) : parsed.list[at].name;
    const std::string phrase = ownerPhrase(parsed.list[at].owner);
    std::vector<world::EffectInstance> next = parsed.list;
    world::removeEffect(next, id);
    return wholeBlock(parsed, next, fmt::format("Remove the {} effect from {}", name, phrase));
}

EffectPatch moveEffectPatch(const EffectsParsed& parsed, const std::string& id, int delta) {
    const std::size_t at = world::findEffect(parsed.list, id);
    if (at >= parsed.list.size()) {
        return refused("That effect is no longer in the project.");
    }
    const std::string name = parsed.list[at].name.empty() ? kindName(parsed.list[at]) : parsed.list[at].name;
    std::vector<world::EffectInstance> next = parsed.list;
    if (!world::moveEffect(next, id, delta)) {
        return refused("It is already at the " + std::string(delta < 0 ? "top" : "bottom") + " of the stack.");
    }
    return wholeBlock(parsed, next, fmt::format("Move the {} effect {}", name, delta < 0 ? "up" : "down"));
}

EffectPatch setEffectTextPatch(const EffectsParsed& parsed, const std::string& id, const std::string& leaf,
                               const std::string& value) {
    const std::size_t at = world::findEffect(parsed.list, id);
    if (at >= parsed.list.size()) {
        return refused("That effect is no longer in the project.");
    }
    const world::EffectSchema* schema = world::effectSchema(parsed.list[at]);
    const world::EffectTextField* row = nullptr;
    if (schema != nullptr) {
        for (const world::EffectTextField& t : schema->texts) {
            if (leaf == t.leaf) {
                row = &t;
            }
        }
    }
    if (row == nullptr) {
        return refused("That effect has no such name to set.");
    }
    std::vector<world::EffectInstance> next = parsed.list;
    if (value.size() >= sizeof(world::MediumSource::grid)) {
        return refused("That name is too long.");
    }
    next[at].values.setText(std::string(schema->key) + "/" + row->leaf, value);
    const std::string name = parsed.list[at].name.empty() ? kindName(parsed.list[at]) : parsed.list[at].name;
    return wholeBlock(parsed, next, fmt::format("Set the {} of the {} effect", row->label, name));
}

std::vector<std::string> effectsPointers() { return {"/effects"}; }

} // namespace avgen::ui::edit
