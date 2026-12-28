#pragma once

// What the person has approved in this project (ADR-3371): a list of things in the picture they said are right, each in
// their own words. The orchestrator records an approval when the person gives one; the reviewer reads the list, so that a
// thing the person has settled is not opened again.
//
// Saved as the project's "approved" block, only when there is an entry, so a project without one writes the file it always
// did. No undo, rollback or snapshot restore touches it: undoing a request does not take back what the person said about an
// earlier picture. Only a withdrawal removes an entry.

#include "core/error.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::params {

inline constexpr std::size_t kApprovedThingLimit = 200;  // characters
inline constexpr std::size_t kApprovedWordsLimit = 1000; // characters
inline constexpr std::size_t kApprovedMost = 100;        // entries

struct ApprovedThing {
    std::string id;      // "a1", "a2", ...: never used again in this list while an entry with a later one is in it
    std::string thing;   // "the glass dome", "the water in the garden"
    std::string words;   // what the person said, in their words
    std::string picture; // the picture they said it about, relative to the project; may be empty
    std::string at;      // UTC, ISO 8601
    [[nodiscard]] bool operator==(const ApprovedThing&) const = default;
};

class ApprovedList {
public:
    [[nodiscard]] const std::vector<ApprovedThing>& items() const { return items_; }
    [[nodiscard]] bool empty() const { return items_.empty(); }
    [[nodiscard]] const ApprovedThing* find(std::string_view id) const;
    bool operator==(const ApprovedList&) const = default;

    // Adds an entry, or renews the one for the same thing (its name compared without case or outer spaces), which keeps its
    // id. Refused for a blank or too long text, and past kApprovedMost.
    [[nodiscard]] Result<ApprovedThing> approve(std::string thing, std::string words, std::string picture, std::string at);
    // False when there is no such entry.
    bool withdraw(std::string_view id);

    // [{id, thing, words, picture?, at}, ...] in the order approved; null when there is none.
    [[nodiscard]] nlohmann::json toJson() const;
    // The load: an entry that cannot be read is left out and `problems` says so (a hand-edited file must still open).
    [[nodiscard]] static ApprovedList fromJsonLenient(const nlohmann::json& block, std::vector<std::string>& problems);

private:
    std::vector<ApprovedThing> items_;
};

} // namespace avgen::params
