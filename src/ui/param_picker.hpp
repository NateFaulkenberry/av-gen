#pragma once

// Choosing one value of the project (ADR-3443): the tree Inspect lists every value in, with its search, inside a popup
// the caller owns. The MIDI panel's destination and the Modulation panel's new route are chosen with it, so a value is
// found in the same place under the same name everywhere.

#include "ui/edit/param_tree.hpp"

#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace avgen::app {
class Engine;
}

namespace avgen::ui {

class ParamPicker {
public:
    // The popup is about to open: the names are read again and the last search is cleared.
    void open(app::Engine& engine);
    // The search field. The caller may put rows of its own between it and the tree, and match them with `query`.
    void search(const char* hint = "Search every value");
    [[nodiscard]] std::string_view query() const { return search_; }
    // The values a route or a control can move; `chosen` is marked. `note` is said beside a value ("" = nothing).
    // Returns the path clicked.
    std::optional<std::string> tree(app::Engine& engine, const std::string& chosen,
                                    const std::function<std::string(const std::string& path)>& note = {});

    // A field that holds a path and opens the tree under it. `nothing`: words for no value, and a row that chooses it; null:
    // there must be one. True when it changed.
    bool field(const char* id, app::Engine& engine, std::string& path, const char* nothing = nullptr);

private:
    edit::ParamTree tree_;
    char search_[96] = "";
};

} // namespace avgen::ui
