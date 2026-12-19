#pragma once

// ADR-3068: a project file is parsed once per open.
//
// Opening a project asked its JSON the same three questions in four places -- is it a world recipe, is it a scene
// document, what does it hold -- and each place read and parsed the whole file again: five full parses of Neon Dreams'
// 22 MB document per open, about 130 ms each on the main thread (measured). Here the last document read is kept in one
// slot, keyed on the path AND the file's exact bytes (the file is read and compared every time, which costs a few
// milliseconds against a parse's hundred), so an edit between two reads is always seen and a hit is the document a
// fresh parse would give: `nlohmann::json::parse(bytes, nullptr, false)`, discarded on a syntax error, as each of the
// four places parsed it.
//
// The slot holds a document only while an open is under way: `takeJsonFile` hands the document to its last reader
// (the project load) and empties the slot, and `forgetJsonFile` empties it when an open ends or is abandoned.

#include <filesystem>
#include <memory>

#include <nlohmann/json.hpp>

namespace avgen {

// The parsed document (discarded when the file is not valid JSON; null when it cannot be read).
[[nodiscard]] std::shared_ptr<const nlohmann::json> readJsonFile(const std::filesystem::path& path);
// The same document, handed over: the slot is emptied, and the document is moved out when nobody else holds it.
// A file that cannot be read gives a discarded document, as parsing an unopened stream did.
[[nodiscard]] nlohmann::json takeJsonFile(const std::filesystem::path& path);
void forgetJsonFile();
// Whether the slot holds a document (for tests and the open's release check).
[[nodiscard]] bool jsonFileHeld();

} // namespace avgen
