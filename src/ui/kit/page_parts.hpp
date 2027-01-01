#pragma once

// More parts of a page (ADR-3453), for the pages that show pictures and things with more to say than a line: Render,
// Overview and Home. The same rules as page.hpp: a page keeps no private copies.

#include "ui/kit/image_cache.hpp"
#include "ui/kit/page.hpp"

#include <imgui.h>

#include <span>
#include <string_view>

namespace avgen::ui::kit {

// A picture to draw in a box. `texture` 0: there is none, and `mark` is drawn in its place.
struct Picture {
    ImTextureID texture = 0;
    ImVec2 uv0{0.0f, 0.0f};
    ImVec2 uv1{1.0f, 1.0f};
    float aspect = 0.0f; // width over height; 0: as the box
    const char* mark = nullptr;
};
// One of an image cache's. While it loads the box is empty; when it cannot be shown the mark says so.
[[nodiscard]] Picture pictureOf(const ImageCache::Image& image, const char* mark);
// The whole of it, as large as the box lets it be, on the box's own ground.
void picture(ImDrawList* dl, ImVec2 min, ImVec2 max, const Picture& picture, float rounding, ImDrawFlags corners = 0);

// A row of two or three lines, under a thin line unless it is the first: a job, a file, something that is wrong.
struct TallRow {
    std::string_view name;
    std::string_view under;
    Tone underTone = Tone::Muted;
    std::string_view third;
    Tone thirdTone = Tone::Muted;
    std::string_view thirdEnd; // after `third`, in its own colour
    Tone thirdEndTone = Tone::Muted;
    const char* icon = nullptr;
    Tone iconTone = Tone::Muted;
    const Picture* picture = nullptr; // before its words, 112 x 63
    float progress = -1.0f;           // 0 to 1: a meter and its percent before `under`
    bool first = false;
    bool wraps = false;               // `under` goes on over more lines: words that a person wrote
    const char* tooltip = nullptr;
};
// -1: nothing; else the mark pressed, or a button, counted after the marks. The last item is the row.
int tallRow(const char* id, const TallRow& row, std::span<const RowMark> marks = {}, std::span<const PageAction> buttons = {});

// The studio's name in its own letters, `width` wide. An item.
void wordmark(float width);
[[nodiscard]] float wordmarkHeight(float width);

// A picture that is a button, `width` wide and 16 by 9. True when it was pressed.
bool pictureButton(const char* id, float width, const Picture& picture, const char* tooltip = nullptr);

// A project on Home: its picture, its name, where it is, and a word at the end.
struct PictureCard {
    std::string_view name;
    std::string_view under;
    std::string_view end;
    Tone underTone = Tone::Muted;
    Picture picture;
    const char* tooltip = nullptr;
};
[[nodiscard]] float pictureCardHeight(float width);
// `id` is the card's own, for a caller's PushID. kRowPressed: the card; else the button pressed, or -1.
int pictureCard(const char* id, float width, const PictureCard& card, std::span<const PageAction> buttons = {},
                const session::Gate& gate = session::Gate::ok());

} // namespace avgen::ui::kit
