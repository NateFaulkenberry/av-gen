#pragma once

// Built-in examples (procedural phase): scene/project files shipped in the repository's
// `examples/` folder and listed by `examples/index.json`:
//   { "examples": [ { "name": "The Temple", "description": "...", "category": "Showcase",
//                     "project": "temple/temple.json" } ] }
// Each entry names a project (preferred: it carries the scene, presets, routes and timeline) or a
// scene file, relative to the index. Nothing is compiled in: the showcases are data.
//
// Nothing in Studio's interface lists them: they are opened with `--example`, or as any project with File > Open. An entry
// with `"live": true` is a project made to be played (live audio input and/or MIDI); every other entry is made to be
// rendered. An optional `"generate"` names the command that makes an entry's generated files.

#include "core/error.hpp"

#include <filesystem>
#include <string>
#include <vector>

namespace avgen::app {

struct ExampleInfo {
    std::string name;
    std::string description;
    std::string category;
    std::filesystem::path file; // absolute path of the project or scene file
    bool live = false;          // `"live": true`: made to be played
    // `"hidden": true` (ADR-1343): kept in the repository and in every index test, for a scene that carries test or
    // engine coverage but is not one to show.
    bool hidden = false;
    // `"diagnostic": true` (ADR-1720): an engineering instrument, not a scene to perform with (the Audio Response Lab).
    bool diagnostic = false;
    // What the entry cannot open without, read from the project when the index loads: the project or scene file
    // itself and the scene file a project names. Absolute.
    std::vector<std::filesystem::path> required;
    std::filesystem::path audio; // the project's song, if it names one; without it the scene opens silent
    std::string generate;        // index `"generate"`: the command that makes the entry's generated files
};

// Whether an entry can be opened here (a file check, no parsing).
enum class ExampleReadiness {
    Ready,       // everything it loads is here
    NoAudio,     // opens, but its song is not on this machine: the scene runs without its audio
    Unavailable, // the project or its scene file is missing: opening it would fail
};
struct ExampleStatus {
    ExampleReadiness readiness = ExampleReadiness::Ready;
    std::vector<std::filesystem::path> missing; // the missing files, required ones first
};
[[nodiscard]] ExampleStatus exampleStatus(const ExampleInfo& example);
// Candidate locations for `examples/`: $AVGEN_EXAMPLES_DIR, <exe>/examples, <exe>/../examples,
// <exe>/../../examples (build tree), <exe>/../Resources/examples, and the source tree.
[[nodiscard]] std::vector<std::filesystem::path> exampleSearchDirs(const std::filesystem::path& executablePath);
// Loads the first index found. Missing index = empty list (not an error); malformed = error.
[[nodiscard]] Result<std::vector<ExampleInfo>> loadExamples(const std::vector<std::filesystem::path>& searchDirs);
[[nodiscard]] Result<std::vector<ExampleInfo>> loadExampleIndex(const std::filesystem::path& indexFile);

} // namespace avgen::app
