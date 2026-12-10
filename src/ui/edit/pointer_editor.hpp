#pragma once

// The pointer-to-editor table (ADR-2406; plan Phase E, E-10): where a JSON pointer in a finding is edited. A finding
// from `project.validate`, `document.validate` or `document.patch` names a document ("project" or "scene") and a JSON
// pointer into it; "Go to" opens the editor that owns what the pointer names. This is the one table that decides, pure
// and tested, so Create's change-set rows (E-13) and the Problems tab use the same answers.
//
// The table names a workspace, a section in it and a subject (a node, a light, a parameter path, a route, a stem). It
// does not open anything: the Edit workspace's sections arrive with E-3, and the hookup is listed as a TODO. A pointer
// the table does not know opens nothing and says where the document can be read (`Advanced`), never a wrong editor.
//
// Matching is by tokens. `#` matches an index and captures it, `*` matches any one token and captures it unescaped
// (`~1` is `/`, `~0` is `~`), `**` matches the rest. The rule with the most literal tokens wins; ties go to the first.

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ui::edit {

enum class Workspace : std::uint8_t { Edit, Render, Inspect, Advanced };
[[nodiscard]] const char* workspaceName(Workspace w);

// The editor inside a workspace. Edit's are its inspector sections and its bottom tabs; Advanced's are the legacy
// panels that keep what Edit cannot yet write.
enum class Section : std::uint8_t {
    None,
    Node,         // Edit inspector: a node
    Light,        // Edit inspector: a light
    Environment,  // Edit inspector
    Camera,       // Edit inspector
    Material,     // Edit inspector
    Parameters,   // Edit inspector: parameter search, opened on one parameter
    Modulation,   // Edit bottom tab
    Timeline,     // Edit bottom tab
    Audio,        // Edit bottom tab
    Assets,       // Inspect
    RenderSettings, // Render workspace
    Effects,      // Edit inspector: the selected owner's effect stack
    World,        // Advanced: the world panel
    Project,      // the project document as a whole; nothing edits it directly
};
[[nodiscard]] const char* sectionName(Section s);

enum class SubjectKind : std::uint8_t { None, Node, Light, Parameter, Route, Track, Stem, Clip, Camera };

struct EditorTarget {
    Workspace workspace = Workspace::Advanced;
    Section section = Section::None;
    SubjectKind subjectKind = SubjectKind::None;
    std::optional<std::size_t> index; // the array index the pointer names (node, light, route, track, stem, clip)
    std::string subject;              // a parameter path, or the node's or light's name when the context resolved it
    std::string detail;               // the rest of the pointer under the subject ("asset", "intensity"), unescaped
    // Edit can write what the pointer names now. False while the write needs the project patch (E1): the section is
    // shown read-only with "Edit in Advanced".
    bool editsNow = false;
    bool known = false; // a rule matched
    std::string say;    // one line for the Go to button: "Open the node in Edit"
};

// Names of things an index stands for, from the caller's reads (`scene.get_summary`, `lighting.list`). Optional.
struct PointerContext {
    std::function<std::optional<std::string>(std::size_t)> nodeName;
    std::function<std::optional<std::string>(std::size_t)> lightName;
};

// Where `pointer` of `document` ("scene" or "project") is edited. `known` is false when no rule matches.
[[nodiscard]] EditorTarget editorFor(std::string_view document, std::string_view pointer, const PointerContext& context = {});

// One concrete pointer per rule of the table (an index `#` is 0, a key `*` is "x"), so a test can sweep every rule.
struct PointerExample {
    std::string document;
    std::string pointer;
};
[[nodiscard]] std::vector<PointerExample> pointerExamples();

// "~1" to "/", "~0" to "~" (RFC 6901).
[[nodiscard]] std::string unescapePointerToken(std::string_view token);

} // namespace avgen::ui::edit
