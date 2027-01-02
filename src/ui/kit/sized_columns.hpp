#pragma once

// A page's columns with a divider between them that the person drags (ADR-3453). How the width is shared is kept in Dear
// ImGui's layout file, as the open headings are (ui/kit/tree_state.hpp): per person, never in the project, as shares of
// the width, so they hold in a window of another size.

#include <functional>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ui::kit {

struct SizedColumn {
    float share = 1.0f;   // of the width, until a divider was dragged
    float least = 200.0f; // the width under which something in it would be cut
};

// Each column's width when `room` is shared by `shares`, or by the columns' own when there are none: no column is under its
// least while there is room for them all.
[[nodiscard]] std::vector<float> columnWidths(std::span<const SizedColumn> columns, std::span<const float> shares, float room);

// As kit::beginColumns, and kit::nextColumn between them. `id` names the page: each number of columns has sizes of its own.
// One column has no divider. A double click on a divider gives every column its first share back.
[[nodiscard]] bool beginSizedColumns(const char* id, std::span<const SizedColumn> columns);
void endSizedColumns();

class ColumnSizes {
public:
    [[nodiscard]] std::span<const float> find(std::string_view key) const; // empty: nobody set them
    void set(const std::string& key, std::vector<float> shares);
    void forget(std::string_view key);

    // The layout file's lines, "<share> <share> ... <key>".
    void readLine(std::string_view line);
    void write(const std::function<void(const std::string& line)>& out) const;
    void clear() { said_.clear(); }

private:
    std::map<std::string, std::vector<float>, std::less<>> said_;
};
[[nodiscard]] ColumnSizes& columnSizes();
// Keeps `columnSizes()` in the current ImGui context's settings file. Once per context, before its first frame.
void keepColumnSizesInLayout();

} // namespace avgen::ui::kit
