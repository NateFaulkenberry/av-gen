#pragma once

// A project that came from someone else (ADR-3500): how it is told from the person's own, and what it is held to.
//
// It is held only on evidence, and there are two kinds:
//   - its document carries `arrived`, which Export for sharing writes into the copy it makes, and which every later save
//     of a held project keeps;
//   - the file carries macOS's mark for something a browser, Mail, Messages or AirDrop brought in, made after this Mac
//     first ran a version that looks for it (`Record::since`). Every project that was here before opens as it always did.
// With neither, it is the person's own, and nothing in this file changes anything about it.
//
// Held, a project reads only what came with it (core/file_fence.hpp), its shaders must pass the shader check, and it
// sends nothing. What was left out is listed; the person may allow it, and that is remembered on this Mac, never in the
// project, where a project could say it of itself.

#include "core/file_fence.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace avgen::app::arrival {

inline constexpr const char* kKey = "arrived"; // {"from": "elsewhere", "id": "..."}; a copy this program makes: "session"

// A file the documents name that is outside, and is there.
struct Outside {
    std::filesystem::path document; // which file names it
    std::string pointer;            // where in it
    std::string written;            // as it is written there
    std::filesystem::path file;     // its real name
};

struct Arrival {
    std::string id;      // the project's, in every save of it
    std::string session; // this opening's. Nobody else can know it, so a copy that carries it is one this program made
    std::filesystem::path home; // the folder the project is in, by its real name
    bool copy = false;   // opened from a copy this program made: what it says about sending is what the person set
    std::vector<Outside> outside;
    std::set<std::string> shaders; // the contents (sha256) the person allowed or added
    std::set<std::string> sending; // "host:port" the person turned on
    fence::Ref fence;
};
using Ref = std::shared_ptr<const Arrival>;

// Where this Mac keeps what the person allowed. Studio sets it at its start, to a file in the preferences folder; with
// none (a test, a tool) nothing is remembered and the macOS mark is not looked at.
void setRecordFile(const std::filesystem::path& file);
[[nodiscard]] std::filesystem::path recordFile();
// Studio's start: writes the moment from which the macOS mark counts, the first time only.
void startCounting();

// The macOS mark's value, "0083;5f1e2d3c;Safari;...". Counts when the "downloaded" bit is set; the second field is when.
struct Mark {
    bool downloaded = false;
    std::int64_t when = 0; // seconds since 1970
};
[[nodiscard]] std::optional<Mark> readMark(const std::string& value);
[[nodiscard]] std::optional<Mark> markOf(const std::filesystem::path& file);

// Who the project at `path` belongs to: null for the person's own. Reads the documents it names that came with it. Any
// thread.
[[nodiscard]] Ref of(const std::filesystem::path& path, const nlohmann::json& document);

// What a held project's document may not say, taken out of it before anything reads it: a folder outside to read the
// scene from, a place outside to write a render to, and sending that the person did not turn on.
struct Held {
    std::string sending; // "host:port" that was turned off; empty when none was
};
Held hold(nlohmann::json& document, const Arrival& arrival);

// Why a held project's shader may not run; empty when it may. Reads the file; never runs it.
[[nodiscard]] std::string shaderProblem(const std::filesystem::path& file, const Arrival& arrival);

// The value of `arrived` in a save, and in a copy this program makes for itself.
[[nodiscard]] nlohmann::json mark(const Arrival& arrival, bool forCopy);
// The value Export for sharing writes: a new id, so nothing allowed here is allowed there.
[[nodiscard]] nlohmann::json newMark();

// The same project, with more allowed: every file that was left out when `files`, and `shaders` and `sending` beside it.
[[nodiscard]] Ref allow(const Arrival& arrival, bool files, const std::set<std::string>& shaders, const std::string& sending);
// The same project, with these shaders' contents allowed while it is open. The same object when they all are already.
[[nodiscard]] Ref withShaders(const Ref& arrival, const std::set<std::string>& shaders);
// The same project, also in the folder it was saved to.
[[nodiscard]] Ref movedTo(const Arrival& arrival, const std::filesystem::path& project);
// After a save: what the saved documents now name outside was the person's own doing, and is remembered as allowed.
// Reads the files; any thread.
void remember(const Ref& arrival, const std::filesystem::path& project, const std::set<std::string>& shaders, const std::string& sending);

} // namespace avgen::app::arrival
