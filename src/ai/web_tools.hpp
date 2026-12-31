#pragma once

// web.read_page (ADR-3430): what one web page says, for an assistant whose own program cannot open one (agy). Claude Code has
// WebFetch, so its roles are not offered this; like files.list it is handed to a session as `SessionOptions::extraTools` and
// is in no catalogue.
//
// The fetch goes by assets/web_fetch's rules, with a smaller size and a shorter time; assets/web_page makes the text. It runs
// on the caller's thread, not the engine's, and Stop ends it. Nothing is written. The last pages read are kept in memory for
// a while, so that the next part of one is the same page's.

#include "ai/tool_api.hpp"

#include <chrono>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace avgen::ai {

inline constexpr std::string_view kWebReadTool = "web.read_page";

inline constexpr std::size_t kWebPageBytes = 4u * 1024u * 1024u;
inline constexpr std::chrono::seconds kWebPageTime{25};
// An address is also a way to send words to whoever is there, so the model's may not be long. (What a page or a redirect
// names is the site's own words, and has the limits of assets/web_page and assets/web_fetch.)
inline constexpr std::size_t kWebAskedAddress = 1'000;

[[nodiscard]] bool isWebTool(std::string_view tool);
[[nodiscard]] std::vector<Tool> webTools();

// What the chat says while it runs, "Reading example.org".
[[nodiscard]] std::string readingWords(const nlohmann::json& arguments);
// The whole address asked for, on one line.
[[nodiscard]] std::string readingAddress(const nlohmann::json& arguments);

} // namespace avgen::ai
