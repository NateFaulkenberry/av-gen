#pragma once

// The project's creative direction (ADR-3203): five short text fields the person writes, or an agent drafts for them to
// keep. The rules about who may overwrite what live HERE, in one value type, so every route that changes the text (the
// person's box, Keep, the agent's tool, an undo, a snapshot restore) goes through the same checks rather than a prompt
// asking nicely.
//
//   Yours   the person's text. Nothing an agent does changes it.
//   Draft   an agent's text. An agent may replace it; the person may keep it (it becomes Yours) or type over it.
//   Empty   no text. Either may fill it.
//
// Saved as the project's "creativeDirection" block, only when some field has text, so a project without one writes the
// file it always did.

#include "core/error.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace avgen::params {

inline constexpr std::size_t kDirectionLimit = 1000; // characters per field

enum class DirectionField : std::uint8_t { World, Mood, Look, Movement, Avoid };
inline constexpr std::size_t kDirectionFields = 5;
enum class DirectionStatus : std::uint8_t { Empty, Draft, Yours };

[[nodiscard]] std::string_view directionKey(DirectionField field);   // "world", "mood", "look", "movement", "avoid"
[[nodiscard]] std::string_view directionLabel(DirectionField field); // "World", "Mood and story", ...
[[nodiscard]] std::optional<DirectionField> directionFieldNamed(std::string_view key);
[[nodiscard]] std::string_view directionStatusName(DirectionStatus status); // "yours", "draft", "empty"

// Characters (UTF-8 code points) in `text`; nullopt when it is not valid UTF-8.
[[nodiscard]] std::optional<std::size_t> directionLength(std::string_view text);
// Why `text` cannot be a field's text, or empty: too long, not UTF-8, or holding control characters.
[[nodiscard]] std::string directionTextProblem(std::string_view text);

struct DirectionRefusal {
    DirectionField field = DirectionField::World;
    std::string reason; // plain English, for the agent and the person
};

struct DirectionDraftOutcome {
    std::vector<DirectionField> applied;
    std::vector<DirectionRefusal> refused;
};

class CreativeDirection {
public:
    struct Entry {
        std::string text;
        bool draft = false; // true: an agent's text
        bool operator==(const Entry&) const = default;
    };

    [[nodiscard]] const Entry& entry(DirectionField field) const { return entries_[static_cast<std::size_t>(field)]; }
    [[nodiscard]] DirectionStatus status(DirectionField field) const;
    [[nodiscard]] bool empty() const;
    bool operator==(const CreativeDirection&) const = default;

    // The person writes `text` (an empty or blank text empties the field). Refused only for a text the field cannot hold.
    [[nodiscard]] Result<void> setByPerson(DirectionField field, std::string text);
    // The person keeps an agent's draft as their own. False when the field is not a draft.
    bool keep(DirectionField field);
    // An agent's drafts. A field holding the person's text is refused and left alone; the others are applied.
    // An empty text empties a draft (and does nothing to an empty field).
    [[nodiscard]] DirectionDraftOutcome applyDrafts(const std::vector<std::pair<DirectionField, std::string>>& drafts);

    // What a snapshot restore or a transaction's rollback does with the direction: the snapshot's text for every field
    // except one that is the person's now and differs, which is kept, because an agent's undo must never remove it.
    // `kept` lists those fields.
    [[nodiscard]] static CreativeDirection restoreKeepingPerson(const CreativeDirection& current,
                                                                const CreativeDirection& snapshot,
                                                                std::vector<DirectionField>* kept = nullptr);

    // {"world": {"text": "...", "status": "yours" | "draft"}, ...}: only the fields with text; null when none.
    [[nodiscard]] nlohmann::json toJson() const;
    // Refuses a block any field of which cannot be read (the document.patch and snapshot readers).
    [[nodiscard]] static Result<CreativeDirection> fromJson(const nlohmann::json& block);
    // The load: a field that cannot be read is left out and `problems` says why (a hand-edited file must still open).
    [[nodiscard]] static CreativeDirection fromJsonLenient(const nlohmann::json& block, std::vector<std::string>& problems);

private:
    std::array<Entry, kDirectionFields> entries_{};
    Entry& at(DirectionField field) { return entries_[static_cast<std::size_t>(field)]; }
};

} // namespace avgen::params
