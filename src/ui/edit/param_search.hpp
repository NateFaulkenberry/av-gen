#pragma once

// Parameter search, the logic half (ADR-2406; plan Phase E, E-5). The Edit inspector's search box finds any parameter in
// the project through `parameter.search`; the view (a result list that opens the row in place, "Show all parameters"
// into Advanced) comes with the inspector sections (E-3). ImGui-free.
//
// The rules are ADR-2366's, for a read whose answer is STRUCTURE (which parameters exist), not values:
//
//   - nothing is asked while the box is empty and no group is chosen, and nothing while the search is not drawn
//   - a query is asked once the text (or a filter) has been still for kDebounce, and only when it changed
//   - the answer is read through the revision-keyed cache with `Refetch::OnScene`: a drag, an edit by an agent or a
//     value moving elsewhere never refetches it; a structural edit (a node, a light, an effect, a camera) refetches the
//     query once, and another project drops it
//   - results are parsed when they change, never every frame; more results are asked for page by page, on request
//
// A hit is a path and its kind. A row's label, range and value are the row reader's (`parameter.get`, 10 Hz, only for
// rows drawn), not the search's.

#include "ui/session/read_cache.hpp"

#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace avgen::ui::edit {

struct ParamHit {
    std::string path;
    std::string kind;
};

class ParamSearch {
public:
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::milliseconds kDebounce{150};
    static constexpr std::size_t kDefaultPage = 40; // parameter.search's own default

    // `cache` is the one the caller moves to the poller's revisions each frame (`ReadCache::update`).
    explicit ParamSearch(session::ReadCache& cache, std::size_t pageSize = kDefaultPage);

    void setQuery(std::string text, Clock::time_point now);
    void setGroup(std::string group, Clock::time_point now);
    void setModulatableOnly(bool on, Clock::time_point now);
    [[nodiscard]] const std::string& query() const { return wanted_.query; }

    // Once a frame while the search is drawn. Not called while it is not: a search not drawn reads nothing.
    void update(Clock::time_point now);
    // The next page of the answer (the "Show more" row). No-op while there is none or one is in flight.
    void loadMore();
    // Forget the answer (another project opened, or the search closed).
    void reset();

    // The hits so far, in the engine's order, every page asked for.
    [[nodiscard]] const std::vector<ParamHit>& hits() const { return hits_; }
    // How many parameters matched in all (the first page's `matched`).
    [[nodiscard]] std::size_t matched() const { return matched_; }
    [[nodiscard]] bool more() const { return hits_.size() < matched_; }
    // A page is in flight, or the box changed and its debounce has not run.
    [[nodiscard]] bool pending() const;
    // What the hits answer (empty: nothing asked).
    [[nodiscard]] const std::string& answeredQuery() const { return asked_.query; }
    [[nodiscard]] const std::optional<ai::ToolError>& error() const { return error_; }

private:
    struct Ask {
        std::string query;
        std::string group;
        bool modulatableOnly = false;
        friend bool operator==(const Ask&, const Ask&) = default;
        [[nodiscard]] bool empty() const { return query.empty() && group.empty(); }
    };
    struct Page {
        const nlohmann::json* from = nullptr;
        std::optional<session::RevisionKey> key;
    };

    void changed(Clock::time_point now) { changedAt_ = now; }
    [[nodiscard]] nlohmann::json argsFor(std::size_t page) const;

    session::ReadCache* cache_;
    std::size_t pageSize_;
    Ask wanted_;
    Ask asked_;
    Clock::time_point changedAt_{};
    std::size_t pages_ = 0; // asked for, of `asked_`
    std::vector<Page> memo_;
    std::vector<std::vector<ParamHit>> parsed_;
    std::vector<ParamHit> hits_;
    std::size_t matched_ = 0;
    bool inFlight_ = false;
    std::optional<ai::ToolError> error_;
};

} // namespace avgen::ui::edit
