#pragma once

// ADR-3336: no agent reads a take's audio, which may hold a voice. Every guard asks this one question of a path, or
// carries the same rule in its own form. Standard library only: the art agent's read guard carries it too.

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <string>

namespace avgen::take {

// The Claude Code Read rule and the sandbox profile's pattern for the same files: `.../takes/<name>/audio.wav`.
inline constexpr const char* kTakeAudioReadRule = "Read(//**/takes/*/audio.wav)";
inline constexpr const char* kTakeAudioSandboxRegex = "/[Tt][Aa][Kk][Ee][Ss]/[^/]+/[Aa][Uu][Dd][Ii][Oo][.][Ww][Aa][Vv]$";
// The folders that hold them. Cloning one as a whole asks nothing about the files inside, and the copy need not be named
// like a take any more, so the sandbox refuses the clone of these folders and of the project that holds them.
inline constexpr const char* kTakeFolderSandboxRegex = "/[Tt][Aa][Kk][Ee][Ss](/[^/]+)?$";

// `path` is a take's audio file, by name, however its letters are cased (the disk may not care).
[[nodiscard]] inline bool isTakeAudio(const std::filesystem::path& path) {
    const auto lower = [](const std::filesystem::path& p) {
        std::string s = p.string();
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    };
    return lower(path.filename()) == "audio.wav" && lower(path.parent_path().parent_path().filename()) == "takes";
}

} // namespace avgen::take
