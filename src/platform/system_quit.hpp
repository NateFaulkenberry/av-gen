#pragma once

// ADR-3455: whether a quit comes from macOS logging out, restarting or shutting down. Such a quit is never answered
// with a question. macOS says why only while its quit event is being handled, which is where SDL raises SDL_EVENT_QUIT.

namespace avgen::platform {

// Watches for that from now on. Once, after SDL_Init.
void watchSystemQuit();

// True once, when a quit since the last call was the system's.
[[nodiscard]] bool takeSystemQuit();

} // namespace avgen::platform
