#include "ui/edit/param_search.hpp"

#include "ui/session/tool_ids.gen.hpp"

namespace avgen::ui::edit {

namespace tool = session::tool;
using nlohmann::json;

ParamSearch::ParamSearch(session::ReadCache& cache, std::size_t pageSize)
    : cache_(&cache), pageSize_(pageSize == 0 ? kDefaultPage : pageSize) {}

void ParamSearch::setQuery(std::string text, Clock::time_point now) {
    if (text != wanted_.query) {
        wanted_.query = std::move(text);
        changed(now);
    }
}

void ParamSearch::setGroup(std::string group, Clock::time_point now) {
    if (group != wanted_.group) {
        wanted_.group = std::move(group);
        changed(now);
    }
}

void ParamSearch::setModulatableOnly(bool on, Clock::time_point now) {
    if (on != wanted_.modulatableOnly) {
        wanted_.modulatableOnly = on;
        changed(now);
    }
}

void ParamSearch::reset() {
    asked_ = Ask{};
    wanted_ = Ask{};
    pages_ = 0;
    memo_.clear();
    parsed_.clear();
    hits_.clear();
    matched_ = 0;
    inFlight_ = false;
    error_.reset();
}

bool ParamSearch::pending() const { return inFlight_ || !(wanted_ == asked_); }

json ParamSearch::argsFor(std::size_t page) const {
    json a{{"limit", pageSize_}, {"offset", page * pageSize_}};
    if (!asked_.query.empty()) {
        a["query"] = asked_.query;
    }
    if (!asked_.group.empty()) {
        a["group"] = asked_.group;
    }
    if (asked_.modulatableOnly) {
        a["modulatableOnly"] = true;
    }
    return a;
}

void ParamSearch::loadMore() {
    if (more() && !inFlight_ && pages_ > 0 && pages_ == parsed_.size()) {
        ++pages_;
    }
}

void ParamSearch::update(Clock::time_point now) {
    // A changed box asks once it has been still; until then the last answer stays.
    if (!(wanted_ == asked_) && now - changedAt_ >= kDebounce) {
        asked_ = wanted_;
        pages_ = asked_.empty() ? 0 : 1;
        memo_.clear();
        parsed_.clear();
        hits_.clear();
        matched_ = 0;
        error_.reset();
    }
    inFlight_ = false;
    bool rebuilt = false;
    memo_.resize(pages_);
    parsed_.resize(pages_);
    const session::RevisionKey key = cache_->key();
    for (std::size_t p = 0; p < pages_; ++p) {
        const session::ReadCache::Read r = cache_->read(tool::parameter_search, argsFor(p), session::Refetch::OnScene);
        inFlight_ = inFlight_ || r.pending;
        if (r.error && r.value == nullptr) {
            error_ = r.error;
            continue;
        }
        if (r.value == nullptr) {
            continue;
        }
        error_ = r.error;
        Page& m = memo_[p];
        // Parsed when the answer is a different one, or a fresh answer for revisions the last parse was not for.
        if (r.value == m.from && (!r.fresh || m.key == key)) {
            continue;
        }
        m.from = r.value;
        m.key = r.fresh ? std::optional<session::RevisionKey>(key) : std::nullopt;
        parsed_[p].clear();
        if (const auto it = r.value->find("parameters"); it != r.value->end() && it->is_array()) {
            for (const json& e : *it) {
                if (e.is_object() && e.contains("path") && e.at("path").is_string()) {
                    parsed_[p].push_back({e.at("path").get<std::string>(), e.value("kind", std::string{})});
                }
            }
        }
        if (p == 0) {
            matched_ = r.value->value("matched", parsed_[p].size());
        }
        rebuilt = true;
    }
    if (rebuilt || hits_.empty()) {
        hits_.clear();
        for (const auto& page : parsed_) {
            hits_.insert(hits_.end(), page.begin(), page.end());
        }
    }
}

} // namespace avgen::ui::edit
