#pragma once

// SDL key events as the command registry's chords (ADR-2294). Cmd and Ctrl both count as Cmd, as the handlers they
// replace accepted either: a binding works on a keyboard without a Command key.

#include "ui/shell/commands.hpp"

#include <SDL3/SDL_keyboard.h>

#include <optional>

namespace avgen::ui::shell {

[[nodiscard]] std::optional<KeyChord> chordFromSdl(SDL_Keycode key, SDL_Keymod mods);

} // namespace avgen::ui::shell
