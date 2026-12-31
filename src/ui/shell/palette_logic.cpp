#include "ui/shell/palette_logic.hpp"

#include "app/project_package.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>

namespace avgen::ui::shell {

namespace {
std::string lower(std::string_view s) {
    std::string out(s);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}
} // namespace

int paletteScore(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) {
        return 1;
    }
    const std::string h = lower(haystack);
    const std::string n = lower(needle);
    if (h.starts_with(n)) {
        return 300;
    }
    if (const auto at = h.find(n); at != std::string::npos) {
        const bool wordStart = at == 0 || std::isalnum(static_cast<unsigned char>(h[at - 1])) == 0;
        return wordStart ? 200 : 120;
    }
    std::size_t i = 0;
    for (const char c : h) {
        if (i < n.size() && c == n[i]) {
            ++i;
        }
    }
    return i == n.size() ? 50 : 0;
}

PaletteQuery parsePaletteQuery(std::string_view raw) {
    PaletteQuery q;
    std::size_t start = 0;
    while (start < raw.size() && raw[start] == ' ') {
        ++start;
    }
    if (start < raw.size() && std::string_view(">?@#/").find(raw[start]) != std::string_view::npos) {
        q.prefix = raw[start];
        ++start;
    }
    std::string_view rest = raw.substr(start);
    while (!rest.empty() && rest.front() == ' ') {
        rest.remove_prefix(1);
    }
    while (!rest.empty() && rest.back() == ' ') {
        rest.remove_suffix(1);
    }
    q.text = std::string(rest);
    return q;
}

std::vector<PaletteItem> paletteItems(std::string_view raw, const PaletteSources& src, std::size_t limit) {
    const PaletteQuery q = parsePaletteQuery(raw);
    std::vector<PaletteItem> out;
    if ((q.prefix == '@' || q.prefix == '#') && src.found.available && !src.perform) {
        const char* what = q.prefix == '@' ? "nodes" : "assets";
        if (src.found.prefix == q.prefix) {
            for (const PaletteItem& item : src.found.items) {
                if (out.size() >= limit) {
                    break;
                }
                out.push_back(item);
            }
        }
        const bool current = src.found.prefix == q.prefix && src.found.forText == q.text;
        if (src.found.pending || !current) {
            PaletteItem row;
            row.kind = PaletteKind::Info;
            row.label = std::string("Searching ") + what + "...";
            row.gate = session::Gate{session::GateState::Disabled, row.label, {}};
            out.insert(out.begin(), row);
        } else if (out.empty()) {
            PaletteItem row;
            row.kind = PaletteKind::Info;
            row.label = q.text.empty() ? std::string("Type to search ") + what : std::string("No ") + what + " match";
            row.gate = session::Gate{session::GateState::Disabled, row.label, {}};
            out.push_back(row);
        } else if (src.found.matched > out.size()) {
            PaletteItem row;
            row.kind = PaletteKind::Info;
            row.label = fmt::format("{} of {} {} shown: type more to narrow", out.size(), src.found.matched, what);
            row.gate = session::Gate{session::GateState::Disabled, row.label, {}};
            out.push_back(row);
        }
        return out;
    }
    if (q.prefix == '@' || q.prefix == '#' || q.prefix == '/') {
        PaletteItem row;
        row.kind = PaletteKind::NotYet;
        row.label = q.prefix == '@' ? "Scene nodes" : q.prefix == '#' ? "Assets" : "Parameters";
        row.detail = q.prefix == '/' ? "Parameter search is not available"
                                     : "Open a project to search its nodes and assets";
        row.gate = session::Gate{session::GateState::Disabled, row.detail, {}};
        out.push_back(row);
        return out;
    }
    const bool commands = q.prefix == '\0' || q.prefix == '>';
    const bool others = q.prefix == '\0' && !src.perform;
    const bool help = (q.prefix == '\0' || q.prefix == '?') && !src.perform;

    if (commands && src.commands != nullptr) {
        for (const Command* c : src.commands->all()) {
            if (src.perform && !c->liveSafe) {
                continue;
            }
            const std::string title = c->displayLabel();
            const int score = std::max({paletteScore(title, q.text), paletteScore(c->category + ": " + title, q.text) - 10,
                                        paletteScore(c->id, q.text) - 20});
            if (score <= 0) {
                continue;
            }
            PaletteItem item;
            item.kind = PaletteKind::Command;
            item.id = c->id;
            item.label = title;
            item.detail = c->category;
            item.whyItStays = c->whyItStays;
            item.keys = c->keysLabel();
            item.gate = src.commands->gateOf(*c, src.gates);
            if (!item.gate.visible()) {
                continue;
            }
            // Usable commands rank above gated ones of the same match.
            item.score = score * 2 + (item.gate.enabled() ? 1 : 0) + 1000;
            out.push_back(std::move(item));
        }
    }
    if (others) {
        for (const std::filesystem::path& p : src.recent) {
            const int score = std::max(paletteScore(app::package::shownName(p), q.text), paletteScore(p.string(), q.text) - 40);
            if (score <= 0) {
                continue;
            }
            PaletteItem item;
            item.kind = PaletteKind::Recent;
            item.id = p.string();
            item.label = app::package::shownName(p);
            item.detail = "Recent project · " + app::package::shownFolder(p).filename().string();
            item.score = score * 2 + 500;
            out.push_back(std::move(item));
        }
    }
    if (help) {
        for (const HelpTopic& t : src.help) {
            const int score = std::max(paletteScore(t.title, q.text), paletteScore(t.id, q.text) - 20);
            if (score <= 0) {
                continue;
            }
            PaletteItem item;
            item.kind = PaletteKind::Help;
            item.id = t.id;
            item.label = t.title;
            item.detail = "Help";
            item.score = score * 2 + (q.prefix == '?' ? 1000 : 0);
            out.push_back(std::move(item));
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const PaletteItem& a, const PaletteItem& b) { return a.score > b.score; });
    if (out.size() > limit) {
        out.resize(limit);
    }
    return out;
}

} // namespace avgen::ui::shell
