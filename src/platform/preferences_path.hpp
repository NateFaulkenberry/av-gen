#pragma once

// Where Studio keeps what is the person's (ADR-2260): the rule behind `platform::preferencesDirectory()`, with no SDL in
// it, so the CPU suite can check it.
//
// `AVGEN_PREFS_DIR`, when set and not empty, replaces the per-user folder. Every capture, ui-script and scripted app run
// sets it, so a run never writes the person's own layout, Recent list or settings. Everything Studio keeps per person
// reads `preferencesDirectory()`, so the one override covers all of it: `recent.json`, `layout.json`, the ImGui ini,
// `settings.json`, `midi-rig.json` and the assistant's `projects/` folder.

#include <filesystem>
#include <optional>

namespace avgen::platform {

inline constexpr const char* kPrefsDirEnv = "AVGEN_PREFS_DIR";

// What an override names, as the folder to use: null or empty means "no override" (nullopt). Otherwise the path made
// absolute and normal, and created when missing. An override that cannot be used gives an EMPTY path, which callers
// already read as "no preferences folder": a run that asked to be isolated must never fall back to the person's own.
[[nodiscard]] std::optional<std::filesystem::path> preferencesOverride(const char* value);

} // namespace avgen::platform
