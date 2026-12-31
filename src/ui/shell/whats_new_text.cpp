#include "ui/shell/whats_new.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <fstream>
#include <iterator>

namespace avgen::ui::shell {

namespace {

std::optional<std::array<int, 3>> parts(std::string_view version) {
    version = version.substr(0, version.find('+'));
    std::array<int, 3> out{};
    const char* at = version.data();
    const char* const end = at + version.size();
    for (std::size_t i = 0; i < out.size(); ++i) {
        if (at == end || *at < '0' || *at > '9') {
            return std::nullopt;
        }
        const auto [next, error] = std::from_chars(at, end, out[i]);
        if (error != std::errc{}) {
            return std::nullopt;
        }
        at = next;
        if (i + 1 < out.size()) {
            if (at == end || *at != '.') {
                return std::nullopt;
            }
            ++at;
        }
    }
    return at == end ? std::optional(out) : std::nullopt;
}

} // namespace

std::vector<WhatsNewEntry> parseWhatsNew(std::string_view json) {
    std::vector<WhatsNewEntry> out;
    const nlohmann::json doc = nlohmann::json::parse(json, nullptr, false);
    if (!doc.is_object() || !doc.contains("entries") || !doc["entries"].is_array()) {
        return out;
    }
    const auto text = [](const nlohmann::json& entry, const char* key) {
        const auto it = entry.find(key);
        return it != entry.end() && it->is_string() ? it->get<std::string>() : std::string();
    };
    for (const nlohmann::json& entry : doc["entries"]) {
        if (!entry.is_object()) {
            continue;
        }
        WhatsNewEntry e{text(entry, "version"), text(entry, "date"), text(entry, "text")};
        const bool plain = std::ranges::none_of(e.text + e.date, [](unsigned char c) { return c < 0x20 || c == 0x7f; });
        if (parts(e.version) && !e.text.empty() && plain) {
            out.push_back(std::move(e));
        }
    }
    return out;
}

std::vector<WhatsNewEntry> loadWhatsNew(const std::filesystem::path& executable) {
    std::ifstream in(executable.parent_path() / ".." / "Resources" / "whats-new.json", std::ios::binary);
    return parseWhatsNew(std::string(std::istreambuf_iterator<char>(in), {}));
}

std::optional<int> compareVersions(std::string_view a, std::string_view b) {
    const auto x = parts(a);
    const auto y = parts(b);
    if (!x || !y) {
        return std::nullopt;
    }
    return *x < *y ? -1 : *x == *y ? 0 : 1;
}

bool versionRose(std::string_view before, std::string_view now) {
    return now.find('+') == std::string_view::npos && compareVersions(before, now) == -1;
}

} // namespace avgen::ui::shell
