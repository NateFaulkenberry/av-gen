#pragma once

// Every value of the project as one tree (ADR-3443), ImGui-free: groups inside groups follow the paths, with names a
// person reads. Inspect's "All values", what is left of a selected object's values, the MIDI target picker and the
// Modulation target picker are all this tree, so a value has one name and one place wherever it is looked for.
//
//   ParamTree    the paths and labels, arranged once when they change
//   treeLines    the headings and rows to draw, for what is open or what a search matches, in drawing order
//   sectionLines the same lines for a curated section (a light's, the camera's, the environment's)
//
// A line is a heading or a row; the drawing half (ui/workspace/inspect_editor_tree.cpp, ui/param_picker.cpp) draws the
// ones in view and nothing else, so a group of thousands costs what is on screen.

#include "ui/edit/inspector_sections.hpp"

#include <cstddef>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ui::edit {

struct ParamEntry {
    std::string path;
    std::string label; // the engine's
};

class ParamTree {
public:
    struct Group {
        std::string key;   // the path it stands for, "post/bloom"
        std::string title; // "Bloom"
        int parent = -1;
        int depth = 0;
        std::vector<int> groups; // in drawing order
        std::vector<int> values; // in drawing order, without the switch
        int gate = -1;           // its on/off value ("post/bloom/enabled"), drawn in the heading
    };
    struct Value {
        std::string path;
        std::string label; // what its row says: never what its headings already say
        int group = -1;
        std::string words; // lower case: the path, the labels and the headings, for the search
    };

    [[nodiscard]] static ParamTree build(const std::vector<ParamEntry>& entries);

    [[nodiscard]] const std::vector<Group>& groups() const { return groups_; }
    [[nodiscard]] const std::vector<Value>& values() const { return values_; }
    [[nodiscard]] const std::vector<int>& roots() const { return roots_; }
    [[nodiscard]] bool has(std::string_view path) const { return paths_.contains(path); }
    // -1 when no such group.
    [[nodiscard]] int find(std::string_view key) const;
    // Every path that starts with `prefix`, in the engine's order.
    [[nodiscard]] std::vector<std::string> under(std::string_view prefix) const;
    [[nodiscard]] bool empty() const { return values_.empty(); }

private:
    std::vector<Group> groups_;
    std::vector<Value> values_; // in the engine's order
    std::vector<int> roots_;
    std::set<std::string, std::less<>> paths_;
};

// One line of the panel, in drawing order.
struct TreeLine {
    enum class Kind : std::uint8_t { Heading, Value };
    Kind kind = Kind::Value;
    int depth = 0;
    // Heading
    std::string key;       // its open state's name
    std::string title;
    std::size_t count = 0; // values under it (while searching: matches)
    bool open = false;
    std::string gate;      // the path of the switch drawn in the heading; "" = none
    Owner owner;           // what "select" on this heading selects; None on most
    // Value
    RowSpec row;
    std::string gatedBy;   // the switch of its group: the row is dimmed while it is off
    // The drawing half's: the height it had when last drawn; 0 = never drawn, or the usual one.
    float height = 0.0f;
};

struct TreeLinesOptions {
    std::string root;                                    // draw only what is inside this group; "" = everything
    std::string keyPrefix;                               // before each heading's key
    int depth = 0;                                       // the first level's
    std::string search;                                  // words, all of which must be found
    const std::set<std::string>* skip = nullptr;         // paths drawn elsewhere
    std::function<bool(const std::string& path)> accept; // null = every value
    std::function<bool(const std::string& key, bool byDefault)> isOpen; // null = the default
    bool openByDefault = false;                          // while searching everything is open by default
    bool switchesAsRows = false;                         // a group's switch is a row like the rest, not in its heading
};
struct TreeLines {
    std::vector<TreeLine> lines;
    std::size_t values = 0; // accepted and matched, open or not
};
[[nodiscard]] TreeLines treeLines(const ParamTree& tree, const TreeLinesOptions& options);

// A curated section's lines: its heading, its groups' headings (`key` is "<title>/<group>") and rows.
[[nodiscard]] std::vector<TreeLine> sectionLines(const InspectorSection& section, const std::string& key, bool openByDefault,
                                                 const std::function<bool(const std::string& key, bool byDefault)>& isOpen);

// Marks the camera's rows that its mode or lens does not use; the reason and its fix are on the first row of each cause
// in a run of rows under one heading.
void markIgnoredCameraRows(std::vector<TreeLine>& lines, int cameraMode, bool explicitFov);

// "Post-processing" for "post", "Depth of field" for "post/dof"; an authored name ("nodes/Fern") as it was written.
[[nodiscard]] std::string groupTitle(std::string_view key);
// `label` without the words its headings (outermost first) already say: "Bloom intensity" under Bloom is "Intensity".
[[nodiscard]] std::string withoutHeadings(std::string label, const std::vector<std::string>& headings);

} // namespace avgen::ui::edit
