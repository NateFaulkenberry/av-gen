#pragma once

// The Effects section, the logic half, ImGui-free (ADR-2462; plan Phase E, E-14).
//
// An effect is an instance attached to an owner (the World, an object, the camera, a light); the project's `effects`
// block is ONE list of them, every owner's (ADR-702), and `world/effects/effect_stack.hpp` is the pure code that adds,
// removes and reorders inside it. The Edit inspector shows the stack of what is selected: the Environment's is the
// World's, an object's, the camera's and a light's are theirs.
//
// Structural edits (add, remove, reorder) are one `document.patch {document: "project"}` of the whole block, built by
// running the same stack code on a copy, so the Edit workspace and Advanced cannot disagree about what "move down" does.
// The patch opens with a `test` of the block as it was read, so an edit made from a stale read is refused whole.
// A value on an effect is an ordinary `fx/<id>/<leaf>` parameter: the inspector draws it as a property row, with the
// same gesture, history entry and live-show refusal as every other value.

#include "ui/edit/inspector_sections.hpp"
#include "world/effects/effect_instance.hpp"
#include "world/effects/effect_registry.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace avgen::ui::edit {

struct EffectsParsed {
    std::vector<world::EffectInstance> list; // every owner's, in the order the document has them
    nlohmann::json raw = nlohmann::json::array(); // the block as read, for the `test`
};
// `content` is `document.get {project}`'s content.
[[nodiscard]] EffectsParsed parseEffects(const nlohmann::json& projectContent);

// The owner an inspector subject has: the Environment is the World, a node an entity, a light its light, the camera the
// camera. Nothing for None.
[[nodiscard]] std::optional<world::EffectOwner> effectOwnerOf(const Owner& subject);
// Whether `effect` belongs to `owner` (a camera owner with no name matches the camera whatever its name; a light matches
// by name or by its parameter id).
[[nodiscard]] bool ownedBy(const world::EffectInstance& effect, const world::EffectOwner& owner);

struct EffectEntry {
    std::string id;
    std::string name;
    std::string kind;   // "Comet": the type's display name
    bool enabled = true;
    bool canMoveUp = false;
    bool canMoveDown = false;
};
// The owner's stack, top first.
[[nodiscard]] std::vector<EffectEntry> stackOf(const EffectsParsed& parsed, const world::EffectOwner& owner);

// The parameter rows one effect shows, in order: its Enabled box, the type's Main rows, then the shared timing rows
// that apply. Each is `fx/<id>/<leaf>` with the schema's label.
struct EffectRow {
    std::string path;
    std::string label;
    std::string tip;
};
[[nodiscard]] std::vector<EffectRow> effectRows(const world::EffectInstance& effect);

// ---- structural edits ----------------------------------------------------------------------------------------------

struct EffectPatch {
    nlohmann::json ops = nlohmann::json::array(); // empty with `error` set when it cannot be done
    std::string label;                            // the history entry: "Add the Comet effect to the World"
    std::string id;                               // add: the new effect's id
    std::string error;
};
[[nodiscard]] EffectPatch addEffectPatch(const EffectsParsed& parsed, const world::EffectOwner& owner, world::EffectKind kind);
[[nodiscard]] EffectPatch removeEffectPatch(const EffectsParsed& parsed, const std::string& id);
// delta -1 is up (towards the top of the stack), +1 down.
[[nodiscard]] EffectPatch moveEffectPatch(const EffectsParsed& parsed, const std::string& id, int delta);

// ADR-3176: the name rows of an effect (a placed volume's grids), each with the name it holds now. A name is not a
// parameter, so these are not rows of `effectRows`; the inspector draws a picker for each and sets it with
// `setEffectTextPatch`, one `document.patch` like any structural edit.
struct EffectTextRow {
    std::string leaf;
    std::string label;
    std::string tip;
    std::string value;
};
[[nodiscard]] std::vector<EffectTextRow> effectTextRows(const world::EffectInstance& effect);
// The scene's fields that read a grid, by name: the scene document's `nodes` and the project's own added nodes
// (`sceneNodes.added`), those of kind `field` whose field is a grid. Either may be null.
[[nodiscard]] std::vector<std::string> gridFieldNames(const nlohmann::json* sceneContent,
                                                      const nlohmann::json* projectContent);
[[nodiscard]] EffectPatch setEffectTextPatch(const EffectsParsed& parsed, const std::string& id, const std::string& leaf,
                                             const std::string& value);

// What the owner is called in a history label and a heading: "the World", "light Key", "Rook".
[[nodiscard]] std::string ownerPhrase(const world::EffectOwner& owner);

// The pointer the section edits, for the landing table.
[[nodiscard]] std::vector<std::string> effectsPointers();

} // namespace avgen::ui::edit
