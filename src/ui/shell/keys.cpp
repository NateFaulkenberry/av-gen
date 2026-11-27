#include "ui/shell/keys.hpp"

#include <SDL3/SDL_keycode.h>

namespace avgen::ui::shell {

std::optional<KeyChord> chordFromSdl(SDL_Keycode key, SDL_Keymod mods) {
    KeyChord c;
    if ((mods & (SDL_KMOD_GUI | SDL_KMOD_CTRL)) != 0) {
        c.mods |= kModCmd;
    }
    if ((mods & SDL_KMOD_SHIFT) != 0) {
        c.mods |= kModShift;
    }
    if ((mods & SDL_KMOD_ALT) != 0) {
        c.mods |= kModAlt;
    }
    if (key >= SDLK_A && key <= SDLK_Z) {
        c.key = std::string(1, static_cast<char>('A' + (key - SDLK_A)));
        return c;
    }
    if (key >= SDLK_0 && key <= SDLK_9) {
        c.key = std::string(1, static_cast<char>('0' + (key - SDLK_0)));
        return c;
    }
    if (key >= SDLK_F1 && key <= SDLK_F12) {
        c.key = "F" + std::to_string(1 + (key - SDLK_F1));
        return c;
    }
    switch (key) {
    case SDLK_SPACE: c.key = "Space"; break;
    case SDLK_RETURN: c.key = "Return"; break;
    case SDLK_ESCAPE: c.key = "Escape"; break;
    case SDLK_DELETE: c.key = "Delete"; break;
    case SDLK_BACKSPACE: c.key = "Backspace"; break;
    case SDLK_TAB: c.key = "Tab"; break;
    case SDLK_LEFT: c.key = "Left"; break;
    case SDLK_RIGHT: c.key = "Right"; break;
    case SDLK_UP: c.key = "Up"; break;
    case SDLK_DOWN: c.key = "Down"; break;
    case SDLK_HOME: c.key = "Home"; break;
    case SDLK_END: c.key = "End"; break;
    case SDLK_PAGEUP: c.key = "PageUp"; break;
    case SDLK_PAGEDOWN: c.key = "PageDown"; break;
    case SDLK_COMMA: c.key = ","; break;
    case SDLK_PERIOD: c.key = "."; break;
    case SDLK_SLASH: c.key = "/"; break;
    default: return std::nullopt;
    }
    return c;
}

} // namespace avgen::ui::shell
