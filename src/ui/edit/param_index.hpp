#pragma once

// The names of every value in the project, for Inspect's tree (ADR-3443): one `parameter.search {names: true}`, read
// through the revision-keyed cache with `Refetch::OnScene`. Which values exist is structure: a drag, playback or an edit
// elsewhere never asks again; a structural edit asks once. The tree is arranged when the answer changes, never per frame,
// and the last one stays on screen while the next is read. Values, ranges and defaults are the row reader's.

#include "ui/edit/param_tree.hpp"
#include "ui/session/read_cache.hpp"

#include <cstdint>

namespace avgen::ui::edit {

class ParamIndex {
public:
    // `cache` is the one the caller moves to the poller's revisions each frame (`ReadCache::update`).
    explicit ParamIndex(session::ReadCache& cache) : cache_(&cache) {}

    // Once a frame while the inspector is drawn.
    void update();
    void reset(); // another project

    [[nodiscard]] bool ready() const { return serial_ != 0; }
    [[nodiscard]] const ParamTree& tree() const { return tree_; }
    // Moves each time the tree is arranged again; 0 before the first.
    [[nodiscard]] std::uint64_t serial() const { return serial_; }

private:
    session::ReadCache* cache_;
    ParamTree tree_;
    std::uint64_t answered_ = 0; // the cache's serial the tree was made from
    std::uint64_t serial_ = 0;
};

} // namespace avgen::ui::edit
