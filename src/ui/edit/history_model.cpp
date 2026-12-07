#include "ui/edit/history_model.hpp"

#include <fmt/format.h>

namespace avgen::ui::edit {

namespace {

std::size_t countOf(const nlohmann::json& list, const nlohmann::json& parent, const std::string& key) {
    std::size_t n = list.is_array() ? list.size() : 0;
    // A compacted list says how many it cut: `<key>More`.
    if (const auto it = parent.find(key + "More"); it != parent.end() && it->is_number_unsigned()) {
        n += it->get<std::size_t>();
    }
    return n;
}

std::string namesOf(const nlohmann::json& list, std::size_t maxNames) {
    std::string out;
    std::size_t shown = 0;
    if (!list.is_array()) {
        return out;
    }
    for (const auto& e : list) {
        if (!e.is_string()) {
            continue;
        }
        if (shown == maxNames) {
            break;
        }
        out += (shown == 0 ? "" : ", ") + e.get<std::string>();
        ++shown;
    }
    return out;
}

// "3 values changed (a, b, c, ...)" for one of parameters/routes/nodes.
void describe(std::vector<std::string>& parts, const nlohmann::json& block, const char* noun, const char* nounPlural,
              std::size_t maxNames) {
    if (!block.is_object()) {
        return;
    }
    for (const char* verb : {"changed", "added", "removed"}) {
        const auto it = block.find(verb);
        if (it == block.end()) {
            continue;
        }
        const std::size_t n = countOf(*it, block, verb);
        if (n == 0) {
            continue;
        }
        std::string text = fmt::format("{} {} {}", n, n == 1 ? noun : nounPlural, verb);
        const std::string names = namesOf(*it, maxNames);
        if (!names.empty()) {
            text += fmt::format(" ({}{})", names, n > maxNames ? ", ..." : "");
        }
        parts.push_back(std::move(text));
    }
}

} // namespace

std::string affectedSummary(const nlohmann::json& affected, std::size_t maxNames) {
    if (!affected.is_object()) {
        return {};
    }
    std::vector<std::string> parts;
    if (const auto it = affected.find("parameters"); it != affected.end()) {
        describe(parts, *it, "value", "values", maxNames);
    }
    if (const auto it = affected.find("nodes"); it != affected.end()) {
        describe(parts, *it, "node", "nodes", maxNames);
    }
    if (const auto it = affected.find("routes"); it != affected.end()) {
        describe(parts, *it, "route", "routes", maxNames);
    }
    if (parts.empty()) {
        // Areas that changed with nothing to count: the timeline, the sequence.
        if (const auto it = affected.find("domains"); it != affected.end() && it->is_array() && !it->empty()) {
            parts.push_back(fmt::format("{} changed", namesOf(*it, 8)));
        }
    }
    std::string out;
    for (const std::string& p : parts) {
        out += (out.empty() ? "" : "\n") + p;
    }
    return out;
}

HistoryView buildHistoryView(const EditHistory& history, std::optional<std::uint64_t> saved) {
    HistoryView view;
    const std::vector<EditHistory::Entry> past = history.undoEntries();
    const std::vector<EditHistory::Entry> future = history.redoEntries();
    const auto rowFor = [&](const EditHistory::Entry& e, HistoryRow::Kind kind, std::size_t depth) {
        HistoryRow r;
        r.kind = kind;
        r.state = e.state;
        r.depth = depth;
        r.label = e.command->label;
        r.author = authorLabel(*e.command);
        r.byAgent = !e.command->author.empty();
        r.saved = saved && *saved == e.state;
        r.affectedText = affectedSummary(e.command->affected);
        return r;
    };
    // Furthest future first: the future list is next-to-redo first, so it is walked backwards.
    for (std::size_t i = future.size(); i-- > 0;) {
        view.rows.push_back(rowFor(future[i], HistoryRow::Kind::Future, past.size() + i + 1));
    }
    for (std::size_t i = past.size(); i-- > 0;) {
        HistoryRow r = rowFor(past[i], HistoryRow::Kind::Past, i + 1);
        r.current = i + 1 == past.size();
        if (r.current) {
            view.current = view.rows.size();
        }
        view.rows.push_back(std::move(r));
    }
    HistoryRow start;
    start.kind = HistoryRow::Kind::Start;
    start.state = history.baseState();
    start.depth = 0;
    start.label = history.baseState() == 0 ? "Opened" : "Start of history";
    start.current = past.empty();
    start.saved = saved && *saved == start.state;
    if (start.current) {
        view.current = view.rows.size();
    }
    view.rows.push_back(std::move(start));
    return view;
}

JumpGate jumpGate(const HistoryRow& row, const std::string& writeRefusal) {
    if (row.current) {
        return {false, "This is where the document is now"};
    }
    if (!writeRefusal.empty()) {
        return {false, writeRefusal};
    }
    return {true, {}};
}

} // namespace avgen::ui::edit
