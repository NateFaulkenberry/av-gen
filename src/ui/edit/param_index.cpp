#include "ui/edit/param_index.hpp"

#include "ui/session/tool_ids.gen.hpp"

namespace avgen::ui::edit {

using nlohmann::json;

void ParamIndex::update() {
    const session::ReadCache::Read r =
        cache_->read(session::tool::parameter_search, json{{"names", true}}, session::Refetch::OnScene);
    if (r.value == nullptr || (serial_ != 0 && r.serial == answered_)) {
        return;
    }
    answered_ = r.serial;
    ++serial_;
    std::vector<ParamEntry> entries;
    if (const auto it = r.value->find("parameters"); it != r.value->end() && it->is_array()) {
        entries.reserve(it->size());
        for (const json& p : *it) {
            entries.push_back({p.value("path", std::string{}), p.value("label", std::string{})});
        }
    }
    tree_ = ParamTree::build(entries);
}

void ParamIndex::reset() {
    tree_ = {};
    answered_ = 0;
    serial_ = 0;
}

} // namespace avgen::ui::edit
