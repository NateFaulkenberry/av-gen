#include "ai/persistent_changes.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cstddef>
#include <string_view>
#include <vector>

namespace avgen::ai {

using nlohmann::json;

std::string shortValue(const json& v) {
    if (v.is_null()) {
        return "(none)";
    }
    if (v.is_boolean()) {
        return v.get<bool>() ? "on" : "off";
    }
    if (v.is_number_integer()) {
        return std::to_string(v.get<long long>());
    }
    if (v.is_number()) {
        return fmt::format("{:.4g}", v.get<double>());
    }
    if (v.is_string()) {
        return "\"" + v.get<std::string>() + "\"";
    }
    if (v.is_array() && v.size() <= 4) {
        std::string out = "[";
        for (std::size_t i = 0; i < v.size(); ++i) {
            out += (i == 0 ? "" : ", ") + shortValue(v[i]);
        }
        return out + "]";
    }
    return v.is_array() ? fmt::format("[{} values]", v.size()) : std::string("(changed)");
}

namespace {

void add(json& out, const char* kind, const std::string& target, const std::string& text, const json& before = nullptr,
         const json& after = nullptr) {
    json c{{"kind", kind}, {"target", target}, {"text", text}};
    if (!before.is_null() || !after.is_null()) {
        c["before"] = before;
        c["after"] = after;
    }
    out.push_back(std::move(c));
}

std::string routeName(const json& r) {
    std::string name = r.value("source", std::string{}) + " -> " + r.value("target", std::string{});
    const int component = r.value("component", -1);
    return component >= 0 ? name + fmt::format(" [{}]", component) : name;
}

} // namespace

json persistentChanges(const json& affected) {
    json out = json::array();
    if (!affected.is_object()) {
        return out;
    }
    if (const auto values = affected.find("values"); values != affected.end() && values->is_array()) {
        for (const json& v : *values) {
            const std::string target = v.value("target", std::string{});
            const json before = v.contains("before") ? v["before"] : json(nullptr);
            const json after = v.contains("after") ? v["after"] : json(nullptr);
            add(out, "parameter", target, fmt::format("{} {} -> {}", target, shortValue(before), shortValue(after)),
                before, after);
        }
    }
    if (const auto p = affected.find("parameters"); p != affected.end() && p->is_object()) {
        // Parameters that were added or removed carry no before/after; a changed one without a reading (a block that
        // omitted `values`) is named all the same.
        for (const auto& [key, verb] : {std::pair<const char*, const char*>{"added", "added"}, {"removed", "removed"}}) {
            for (const json& path : p->value(key, json::array())) {
                add(out, "parameter", path.get<std::string>(), fmt::format("{} {}", path.get<std::string>(), verb));
            }
        }
        if (!affected.contains("values")) {
            for (const json& path : p->value("changed", json::array())) {
                add(out, "parameter", path.get<std::string>(), fmt::format("{} changed", path.get<std::string>()));
            }
        }
    }
    if (const auto r = affected.find("routes"); r != affected.end() && r->is_object()) {
        for (const char* verb : {"added", "removed", "changed"}) {
            for (const json& route : r->value(verb, json::array())) {
                add(out, "route", routeName(route), fmt::format("route {} {}", routeName(route), verb));
            }
        }
    }
    if (const auto n = affected.find("nodes"); n != affected.end() && n->is_object()) {
        for (const char* verb : {"added", "removed", "changed"}) {
            for (const json& name : n->value(verb, json::array())) {
                add(out, "node", name.get<std::string>(), fmt::format("node '{}' {}", name.get<std::string>(), verb));
            }
        }
    }
    if (const auto d = affected.find("domains"); d != affected.end() && d->is_array()) {
        for (const json& domain : *d) {
            const std::string name = domain.get<std::string>();
            if (name == "timeline" || name == "presets" || name == "sequence") {
                add(out, name.c_str(), name, fmt::format("the {} changed", name));
            }
        }
    }
    return out;
}

namespace {

// What a person wants named first: things that appeared or went, then whole domains, then values, then the rest.
int reportRank(const json& c) {
    const std::string kind = c.value("kind", std::string{});
    const std::string text = c.value("text", std::string{});
    const bool addedOrRemoved = text.ends_with(" added") || text.ends_with(" removed");
    if (kind == "node") {
        return addedOrRemoved ? 0 : 4;
    }
    if (kind == "route") {
        return 1;
    }
    if (kind == "parameter") {
        return c.contains("before") ? 3 : 5;
    }
    return 2; // timeline, presets, sequence
}

bool shortReading(const json& v) {
    if (v.is_null() || v.is_boolean() || v.is_number()) {
        return true;
    }
    if (v.is_string()) {
        return v.get_ref<const std::string&>().size() <= 80;
    }
    return v.is_array() && v.size() <= 4 && std::all_of(v.begin(), v.end(), [](const json& x) { return x.is_number(); });
}

constexpr std::size_t kChangesPageChars = 16'000;

} // namespace

json compactChanges(const json& changes, const json& args) {
    const std::string kind = args.value("kind", std::string{});
    const std::string target = args.value("target", std::string{});
    const bool detail = args.value("detail", false);
    std::size_t limit = 40;
    if (const auto it = args.find("limit"); it != args.end() && it->is_number_integer() && it->get<long long>() > 0) {
        limit = std::min<std::size_t>(static_cast<std::size_t>(it->get<long long>()), 500);
    }
    std::size_t offset = 0;
    if (const auto it = args.find("offset"); it != args.end() && it->is_number_integer() && it->get<long long>() > 0) {
        offset = static_cast<std::size_t>(it->get<long long>());
    }

    json counts = json::object();
    std::vector<const json*> matching;
    if (changes.is_array()) {
        for (const json& c : changes) {
            const std::string k = c.value("kind", std::string{});
            counts[k] = counts.value(k, 0) + 1;
            if ((kind.empty() || k == kind) && (target.empty() || c.value("target", std::string{}).starts_with(target))) {
                matching.push_back(&c);
            }
        }
    }
    // Most telling first, but every kind of change gets named on the first page: the ranks take turns, eight at a
    // time, so three hundred nodes added do not hide the one value that was set.
    {
        std::vector<std::vector<const json*>> byRank(6);
        for (const json* c : matching) {
            byRank[static_cast<std::size_t>(reportRank(*c))].push_back(c);
        }
        matching.clear();
        constexpr std::size_t kTurn = 8;
        for (std::size_t round = 0;; ++round) {
            bool any = false;
            for (const auto& bucket : byRank) {
                for (std::size_t j = round * kTurn; j < bucket.size() && j < (round + 1) * kTurn; ++j) {
                    matching.push_back(bucket[j]);
                    any = true;
                }
            }
            if (!any) {
                break;
            }
        }
    }

    json page = json::array();
    std::size_t chars = 0;
    std::size_t i = std::min(offset, matching.size());
    for (; i < matching.size() && page.size() < limit; ++i) {
        const json& c = *matching[i];
        json line{{"kind", c.value("kind", std::string{})},
                  {"target", c.value("target", std::string{})},
                  {"text", c.value("text", std::string{})}};
        if (c.contains("before") && (detail || (shortReading(c["before"]) && shortReading(c.value("after", json()))))) {
            line["before"] = c["before"];
            line["after"] = c.value("after", json());
        }
        const std::size_t size = line.dump().size();
        if (!page.empty() && chars + size > kChangesPageChars) {
            break;
        }
        chars += size;
        page.push_back(std::move(line));
    }
    const std::size_t count = changes.is_array() ? changes.size() : 0;
    return json{{"count", count},
                {"counts", std::move(counts)},
                {"matches", matching.size()},
                {"offset", offset},
                {"nextOffset", i < matching.size() ? json(i) : json(nullptr)},
                {"changes", std::move(page)}};
}

} // namespace avgen::ai
