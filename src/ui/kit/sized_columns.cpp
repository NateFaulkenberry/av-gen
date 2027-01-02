#include "ui/kit/sized_columns.hpp"

#include "ui/kit/page.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/theme.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace avgen::ui::kit {

std::vector<float> columnWidths(std::span<const SizedColumn> columns, std::span<const float> shares, float room) {
    const std::size_t n = columns.size();
    std::vector<float> share(n);
    float least = 0.0f;
    for (std::size_t i = 0; i < n; ++i) {
        share[i] = shares.size() == n ? shares[i] : columns[i].share;
        least += columns[i].least;
    }
    std::vector<float> out(n, 0.0f);
    if (least >= room) { // no room for them all: each gives up as much of its least
        for (std::size_t i = 0; i < n; ++i) {
            out[i] = least > 0.0f ? room * columns[i].least / least : room / static_cast<float>(n);
        }
        return out;
    }
    std::vector<bool> held(n, false); // at its least
    for (bool again = true; again;) {
        again = false;
        float left = room;
        float sum = 0.0f;
        for (std::size_t i = 0; i < n; ++i) {
            held[i] ? left -= columns[i].least : sum += share[i];
        }
        for (std::size_t i = 0; i < n; ++i) {
            out[i] = held[i] ? columns[i].least : left * share[i] / sum;
        }
        for (std::size_t i = 0; i < n; ++i) {
            if (!held[i] && out[i] < columns[i].least) {
                held[i] = again = true;
            }
        }
    }
    return out;
}

// ---- what is kept ----------------------------------------------------------------------------------------------------------

std::span<const float> ColumnSizes::find(std::string_view key) const {
    const auto it = said_.find(key);
    return it == said_.end() ? std::span<const float>() : std::span<const float>(it->second);
}

void ColumnSizes::set(const std::string& key, std::vector<float> shares) {
    said_[key] = std::move(shares);
    if (ImGui::GetCurrentContext() != nullptr) {
        ImGui::MarkIniSettingsDirty();
    }
}

void ColumnSizes::forget(std::string_view key) {
    if (const auto it = said_.find(key); it != said_.end()) {
        said_.erase(it);
        if (ImGui::GetCurrentContext() != nullptr) {
            ImGui::MarkIniSettingsDirty();
        }
    }
}

void ColumnSizes::readLine(std::string_view line) {
    const std::string all(line);
    std::vector<float> shares;
    const char* at = all.c_str();
    for (;;) {
        char* end = nullptr;
        const float v = std::strtof(at, &end);
        if (end == at || *end != ' ') {
            break;
        }
        if (!std::isfinite(v) || v <= 0.0f) {
            return;
        }
        shares.push_back(v);
        at = end + 1;
    }
    if (shares.size() > 1 && *at != '\0') {
        said_[at] = std::move(shares);
    }
}

void ColumnSizes::write(const std::function<void(const std::string&)>& out) const {
    for (const auto& [key, shares] : said_) {
        std::string line;
        for (const float s : shares) {
            line += fmt::format("{:.4f} ", s);
        }
        out(line + key);
    }
}

ColumnSizes& columnSizes() {
    static ColumnSizes sizes;
    return sizes;
}

void keepColumnSizesInLayout() {
    constexpr const char* kType = "AvgenColumns";
    if (ImGui::FindSettingsHandler(kType) != nullptr) {
        return;
    }
    ImGuiSettingsHandler h;
    h.TypeName = kType;
    h.TypeHash = ImHashStr(kType);
    h.ReadInitFn = [](ImGuiContext*, ImGuiSettingsHandler*) { columnSizes().clear(); };
    h.ReadOpenFn = [](ImGuiContext*, ImGuiSettingsHandler*, const char*) -> void* { return &columnSizes(); };
    h.ReadLineFn = [](ImGuiContext*, ImGuiSettingsHandler*, void*, const char* line) { columnSizes().readLine(line); };
    h.WriteAllFn = [](ImGuiContext*, ImGuiSettingsHandler* handler, ImGuiTextBuffer* buf) {
        buf->appendf("[%s][Sizes]\n", handler->TypeName);
        columnSizes().write([&](const std::string& line) { buf->appendf("%s\n", line.c_str()); });
        buf->append("\n");
    };
    ImGui::AddSettingsHandler(&h);
}

// ---- drawn -----------------------------------------------------------------------------------------------------------------

namespace {

struct Drawn { // the columns between begin and end, and the divider that is held (one pointer, one of it)
    std::string key;
    std::vector<SizedColumn> columns;
    std::vector<float> widths;
    ImGuiID held = 0;
    float from = 0.0f;
    bool moved = false; // a press alone sets nothing
    float top = 0.0f;
    std::vector<float> was;
};
Drawn& drawn() {
    static Drawn d;
    return d;
}

} // namespace

bool beginSizedColumns(const char* id, std::span<const SizedColumn> columns) {
    Drawn& d = drawn();
    d.key = fmt::format("{}/{}", id, columns.size());
    d.columns.assign(columns.begin(), columns.end());
    const float gaps = metrics().columnGap * static_cast<float>(columns.size() - 1);
    d.widths = columnWidths(columns, columnSizes().find(d.key), std::max(1.0f, ImGui::GetContentRegionAvail().x - gaps));
    d.top = ImGui::GetCursorScreenPos().y;
    return beginColumns(id, d.widths);
}

void endSizedColumns() {
    Drawn& d = drawn();
    ImGuiWindow* w = ImGui::GetCurrentWindow();
    std::vector<float> between; // a column ends in the middle of the gap
    for (std::size_t i = 0; i + 1 < d.columns.size(); ++i) {
        between.push_back(GImGui->CurrentTable->Columns[static_cast<int>(i)].MaxX);
    }
    endColumns();
    const ImVec2 cursor = ImGui::GetCursorScreenPos();
    const ImVec2 end = w->DC.CursorMaxPos; // a divider is as high as the page shows, and adds nothing to what it scrolls
    const ImVec2 ideal = w->DC.IdealMaxPos;
    const float top = std::max(w->InnerClipRect.Min.y, d.top);
    const float bottom = w->InnerClipRect.Max.y;
    const float gap = metrics().columnGap;
    for (std::size_t i = 0; i < between.size() && bottom > top; ++i) {
        const std::string id = fmt::format("##divider{}", i + 1);
        ImGui::SetCursorScreenPos(ImVec2(between[i] - gap * 0.5f, top));
        ImGui::InvisibleButton(id.c_str(), ImVec2(gap, bottom - top));
        const ImGuiID item = ImGui::GetItemID();
        const bool active = ImGui::IsItemActive();
        const bool lit = active || ImGui::IsItemHovered();
        if (lit) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        }
        if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            columnSizes().forget(d.key);
            d.held = 0;
        } else if (ImGui::IsItemActivated()) {
            d.held = item;
            d.from = ImGui::GetIO().MousePos.x;
            d.moved = false;
            d.was = d.widths;
        } else if (active && d.held == item && d.was.size() == d.columns.size() && (d.moved || ImGui::GetIO().MousePos.x != d.from)) {
            d.moved = true;
            // The two beside it share what they had: the others stay as they are.
            const float both = d.was[i] + d.was[i + 1];
            const float most = std::max(d.columns[i].least, both - d.columns[i + 1].least);
            std::vector<float> now = d.was;
            now[i] = std::clamp(d.was[i] + ImGui::GetIO().MousePos.x - d.from, std::min(d.columns[i].least, most), most);
            now[i + 1] = both - now[i];
            float all = 0.0f;
            for (const float v : now) {
                all += v;
            }
            for (float& v : now) {
                v /= all;
            }
            if (!std::ranges::equal(now, columnSizes().find(d.key))) {
                columnSizes().set(d.key, std::move(now));
            }
        }
        const float x = std::round(between[i]);
        if (lit) {
            w->DrawList->AddRectFilled(ImVec2(x, top), ImVec2(x + 2.0f, bottom), ImGui::GetColorU32(palette().accent));
        } else {
            divider(w->DrawList, ImVec2(x, top), bottom - top, true);
        }
    }
    w->DC.CursorMaxPos = end;
    w->DC.IdealMaxPos = ideal;
    ImGui::SetCursorScreenPos(cursor);
    w->DC.IsSetPos = false;
}

} // namespace avgen::ui::kit
