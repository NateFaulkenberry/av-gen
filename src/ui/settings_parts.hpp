#pragma once

// What both files of Settings draw with (settings_panel.cpp, settings_assistant.cpp): a value with its button at the end of
// the row, words the tests can find, a choice from a list, and a path as a person reads it.

#include "ui/kit/page.hpp"

#include <imgui.h>

#include <span>
#include <string>
#include <string_view>

namespace avgen::ui::settings_parts {

// A text field needs room to type in.
void room(std::string& buffer, std::size_t size);
// What was typed, without blanks at its ends.
[[nodiscard]] std::string typed(const std::string& buffer);
// "/Users/me/Music" as "~/Music", and back. Any other path, and one that is no full path, as it is.
[[nodiscard]] std::string shortPath(std::string_view path);
[[nodiscard]] std::string fullPath(std::string_view path);
// "", or why a typed path can't be used.
[[nodiscard]] std::string pathProblem(const std::string& path);

// Words on a row, cut to `width` (0: what is left of the row), the whole of them in the tooltip. An item a test can find.
void say(std::string_view text, ImU32 colour = 0, float width = 0.0f);
// Such words, and a button against the right edge. True when it was pressed.
bool sayAnd(std::string_view text, ImU32 colour, const char* button, const kit::ButtonLook& look = {},
            const session::Gate& gate = session::Gate::ok());
// A text field with a button after it, over the row's width. True when the field was left changed; `pressed` is the button.
bool fieldAnd(const char* id, const char* hint, std::string& buffer, const char* button, bool& pressed,
              const session::Gate& gate = session::Gate::ok());
// One of `options`, and the one in force when it is none of them. True when another was picked.
bool choose(const char* id, std::string& value, std::span<const std::string_view> options, std::string (*label)(std::string_view));
// The rest of the card: a muted heading's words wrapped under it.
void passage(std::string_view heading, std::string_view words);

} // namespace avgen::ui::settings_parts
