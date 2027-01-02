#include "api/render_verdict.hpp"

#include "api/jobs.hpp"

#include <fmt/format.h>
#include <fmt/ranges.h>

#include <array>
#include <cstdint>
#include <fstream>
#include <string_view>

namespace avgen::api {

namespace {

using nlohmann::json;
namespace fs = std::filesystem;

const json& at(const json& j, const char* key) {
    static const json kNone;
    if (!j.is_object()) {
        return kNone;
    }
    const auto it = j.find(key);
    return it == j.end() ? kNone : *it;
}

std::string text(const json& j, const char* key) {
    const json& v = at(j, key);
    return v.is_string() ? v.get<std::string>() : std::string();
}

std::optional<double> number(const json& j, const char* key) {
    const json& v = at(j, key);
    return v.is_number() ? std::optional(v.get<double>()) : std::nullopt;
}

std::optional<std::size_t> tierRank(std::string_view tier) {
    constexpr std::array<std::string_view, 4> kTiers{"preview", "realtime", "high", "offline"};
    for (std::size_t i = 0; i < kTiers.size(); ++i) {
        if (kTiers[i] == tier) {
            return i;
        }
    }
    return std::nullopt;
}

// "clouds", "clouds and mist", "clouds, mist and other effects".
std::string joined(const std::vector<std::string>& things) {
    if (things.size() == 1) {
        return things[0];
    }
    return things.size() == 2 ? things[0] + " and " + things[1]
                              : fmt::format("{}, {} and other effects", things[0], things[1]);
}

} // namespace

RenderVerdict renderVerdict(const json& record) {
    RenderVerdict out;
    const json& request = at(record, "request");
    const json& render = at(at(record, "provenance"), "render");
    bool known = true;

    if (const std::string state = text(record, "state"); state == "failed" || state == "cancelled") {
        out.reasons.emplace_back("not finished");
    }
    // A rehearsal's made-up notes and a layer being tried are not the project as it is.
    if (const std::string tool = text(record, "tool"); !tool.empty() && tool != "render.capture" && tool != "render.start") {
        out.reasons.emplace_back("test picture");
    }

    const std::string view = text(render, "view");
    if (view == "draft") {
        out.reasons.emplace_back("Draft view");
    }
    known = known && !view.empty();

    const auto tier = tierRank(text(render, "tier"));
    const auto projectTier = tierRank(text(render, "projectTier"));
    const auto samples = number(at(request, "pathtrace"), "samples");
    const auto projectSamples = number(render, "projectSamples");
    if ((tier && projectTier && *tier < *projectTier) || (samples && projectSamples && *samples < *projectSamples)) {
        out.reasons.emplace_back("lower quality");
    }
    known = known && tier && projectTier;

    const json& preRoll = at(record, "preRoll");
    const json& missing = at(record, "missing");
    if (missing.is_array()) {
        std::vector<std::string> unformed;
        bool noBlur = false;
        for (const json& m : missing) {
            if (m.is_string() && m.get<std::string>() == "motion blur") {
                noBlur = true;
            } else if (m.is_string()) {
                unformed.push_back(m.get<std::string>());
            }
        }
        if (!unformed.empty()) {
            out.reasons.push_back(joined(unformed) + " not fully formed");
        }
        if (noBlur) {
            out.reasons.emplace_back("no motion blur");
        }
    }
    known = known && (preRoll.is_object() || (preRoll.is_string() && missing.is_array()));

    const auto width = number(request, "width");
    const auto height = number(request, "height");
    const auto projectWidth = number(at(render, "projectSize"), "width");
    const auto projectHeight = number(at(render, "projectSize"), "height");
    if (width && height && projectWidth && projectHeight) {
        if (*width * 2.0 < *projectWidth || *height * 2.0 < *projectHeight) {
            out.reasons.emplace_back("small picture");
        }
    } else {
        known = false;
    }

    if (!out.reasons.empty()) {
        out.final = false;
    } else if (known) {
        out.final = true;
    }
    return out;
}

std::string verdictLabel(const RenderVerdict& verdict) {
    if (!verdict.final) {
        return {};
    }
    return *verdict.final ? std::string("Final") : fmt::format("Preview: {}", fmt::join(verdict.reasons, ", "));
}

void putVerdict(json& into, const RenderVerdict& verdict) {
    into["final"] = verdict.final ? json(*verdict.final) : json(nullptr);
    into["previewReasons"] = verdict.reasons;
}

json fullRenderCall(const json& record, const fs::path& file) {
    const RenderVerdict verdict = renderVerdict(record);
    const std::string tool = text(record, "tool");
    const std::string state = text(record, "state");
    if (verdict.final.value_or(true) || file.empty() || (tool != "render.capture" && tool != "render.start") ||
        state == "failed" || state == "cancelled") {
        return nullptr;
    }
    // As the project names it, when it is inside the project.
    fs::path from = file;
    if (const std::string project = text(at(at(record, "provenance"), "project"), "file"); !project.empty()) {
        const fs::path relative = file.lexically_relative(fs::path(project).parent_path());
        if (!relative.empty() && *relative.begin() != "..") {
            from = relative;
        }
    }
    const fs::path to = from.parent_path() / (from.stem().string() + "-full" + from.extension().string());
    json arguments{{"path", to.generic_string()}};
    if (tool == "render.start") {
        arguments["output"] = text(at(record, "request"), "format");
    }
    if (const json& take = at(at(record, "provenance"), "take"); take.is_object()) { // a performance is named, not copied
        const json& request = at(record, "request");
        arguments["take"] = at(take, "name");
        arguments["offsetMs"] = number(take, "offsetMs").value_or(0.0);
        arguments["range"] = fmt::format("{}:{}", number(request, "start").value_or(0.0), number(request, "end").value_or(0.0));
    } else {
        arguments["sameAs"] = from.generic_string();
    }
    return json{{"tool", tool}, {"arguments", std::move(arguments)}};
}

std::string verdictLine(const RenderVerdict& verdict, const json& fullRender) {
    std::string line = verdictLabel(verdict);
    if (fullRender.is_object()) {
        line += fmt::format(". Before you show it to the person, render it in full: {} {}", text(fullRender, "tool"),
                            at(fullRender, "arguments").dump());
    }
    return line;
}

json renderRecordOf(const fs::path& given) {
    std::error_code ec;
    const fs::path file = given.has_filename() ? given : given.parent_path(); // "renders/seq/"
    for (const fs::path& manifest : {renderManifestPath(true, file, {}), renderManifestPath(false, {}, file),
                                     renderManifestPath(false, {}, file.parent_path())}) {
        if (!fs::is_regular_file(manifest, ec)) {
            continue;
        }
        std::ifstream in(manifest);
        json doc = json::parse(in, nullptr, false);
        if (!doc.is_object() || text(doc, "format") != kRenderManifestFormat) {
            continue;
        }
        // A folder's record is this file's only if it lists it.
        if (manifest.parent_path() == file.parent_path() && manifest.filename() == kSequenceManifestName) {
            bool listed = false;
            for (const json& o : at(doc, "outputs")) {
                listed = listed || text(o, "path") == file.filename().string();
            }
            if (!listed) {
                continue;
            }
        }
        return doc;
    }
    return nullptr;
}

} // namespace avgen::api
