#include "ui/workspace/edit_direction.hpp"

#include "ui/kit/widgets.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"

#include <fmt/format.h>
#include <imgui.h>

#include <algorithm>
#include <cfloat>
#include <cmath>

namespace avgen::ui::workspace {

namespace tool = avgen::ui::session::tool;
using nlohmann::json;

namespace {

void muted(std::string_view text) {
    ImGui::PushStyleColor(ImGuiCol_Text, palette().textMuted);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    ImGui::PopTextWrapPos();
    ImGui::PopStyleColor();
}

const char* formatFor(edit::DirectionKind kind) {
    switch (kind) {
    case edit::DirectionKind::Seconds: return "%.1f s";
    case edit::DirectionKind::MetersPerSecond: return "%.1f m/s";
    case edit::DirectionKind::DegreesPerSecond: return "%.0f deg/s";
    case edit::DirectionKind::Count: return "%.0f";
    case edit::DirectionKind::Seed: return "%.0f";
    case edit::DirectionKind::Choice: break;
    }
    return "%.2f";
}

double speedFor(edit::DirectionKind kind) {
    switch (kind) {
    case edit::DirectionKind::Seconds: return 0.1;
    case edit::DirectionKind::MetersPerSecond: return 0.5;
    case edit::DirectionKind::DegreesPerSecond: return 1.0;
    default: return 0.1;
    }
}

} // namespace

void DirectionSection::reset() {
    directionParsed_.reset();
    spansParsed_.reset();
    direction_ = edit::directionDefaults();
    spans_.clear();
    known_ = false;
    fields_.reset();
}

void DirectionSection::set(const edit::DirectionRow& row, const json& value, Clock::time_point now) {
    // Refused here with the engine's own words when it would be, so a bad value leaves no history entry.
    if (const std::string why = edit::directionRefusal(direction_, row.key, value); !why.empty()) {
        lastRefusal_ = why;
        return;
    }
    lastRefusal_.clear();
    fields_.patch(edit::directionLabel(row, value), edit::directionPatch(direction_, row.key, value), now);
}

void DirectionSection::draw(Clock::time_point now) {
    session::ReadCache& cache = *env_.cache;
    const session::RevisionKey key = cache.key();
    const session::ReadCache::Read read = cache.read(tool::document_get, json{{"document", "project"}}, session::Refetch::OnProject);
    direction_ = directionParsed_.get(read, key, [](const json& r) {
        const auto c = r.find("content");
        return c == r.end() ? edit::directionDefaults() : edit::parseDirection(*c);
    });
    spans_ = spansParsed_.get(read, key, [](const json& r) {
        const auto c = r.find("content");
        return c == r.end() ? std::vector<edit::SpanRow>{} : edit::parseSpans(*c);
    });
    known_ = directionParsed_.has() && read.value != nullptr;

    ImGui::PushID("camera.direction");
    if (ImGui::CollapsingHeader("Direction", ImGuiTreeNodeFlags_DefaultOpen)) {
        drawDirection(now);
    }
    if (ImGui::CollapsingHeader("Shot spans", ImGuiTreeNodeFlags_DefaultOpen)) {
        drawSpans(now);
    }
    fields_.drawNote(now);
    ImGui::PopID();
}

void DirectionSection::drawDirection(Clock::time_point now) {
    muted("How the Auto-director cuts this film. These are the project's settings; the shots they make are below.");
    if (!known_) {
        muted("Reading the project...");
        return;
    }
    const session::Gate gate = fields_.gate();
    float labelWidth = 0.0f;
    for (const edit::DirectionRow& row : edit::directionRows()) {
        labelWidth = std::max(labelWidth, ImGui::CalcTextSize(row.label.c_str()).x);
    }
    labelWidth += 16.0f;
    for (const edit::DirectionRow& row : edit::directionRows()) {
        ImGui::PushID(row.key.c_str());
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(row.label.c_str());
        if (ImGui::IsItemHovered() && !row.tip.empty()) {
            ImGui::SetTooltip("%s", row.tip.c_str());
        }
        ImGui::SameLine(labelWidth);
        const json& value = direction_.contains(row.key) ? direction_.at(row.key) : json();
        if (row.kind == edit::DirectionKind::Choice) {
            const std::string current = value.is_string() ? value.get<std::string>() : std::string{};
            const auto at = std::find(row.choices.begin(), row.choices.end(), current);
            const std::string shown = at == row.choices.end() ? current : row.shown[static_cast<std::size_t>(at - row.choices.begin())];
            ImGui::BeginDisabled(!gate.enabled());
            ImGui::SetNextItemWidth(160.0f);
            if (ImGui::BeginCombo("##v", shown.c_str())) {
                for (std::size_t i = 0; i < row.choices.size(); ++i) {
                    if (ImGui::Selectable(row.shown[i].c_str(), row.choices[i] == current) && row.choices[i] != current) {
                        set(row, row.choices[i], now);
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::EndDisabled();
            if (!gate.enabled() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                kit::gateTooltip(gate);
            }
        } else {
            double due = 0.0;
            if (fields_.number("dir." + row.key, formatFor(row.kind), value.is_number() ? value.get<double>() : 0.0,
                               speedFor(row.kind), row.lo, row.hi, 120.0f, gate, now, due)) {
                const bool whole = row.kind == edit::DirectionKind::Count || row.kind == edit::DirectionKind::Seed;
                set(row, whole ? json(static_cast<long long>(std::llround(due))) : json(std::round(due * 10.0) / 10.0), now);
            }
        }
        ImGui::PopID();
    }
    if (!lastRefusal_.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, palette().warning);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(lastRefusal_.c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }
    drawLastCut(now);
}

// G-9: what the cut this session made actually does, per section, and a Re-cut when the settings moved since. A setting
// changed while the director steers only edits the saved setting; the film changes when someone asks.
void DirectionSection::drawLastCut(Clock::time_point) {
    const session::ReadCache::Read cam = env_.cache->read(tool::camera_get, json::object(), session::Refetch::OnProject);
    if (cam.value == nullptr) {
        return;
    }
    const auto it = cam.value->find("director");
    if (it == cam.value->end() || !it->is_object()) {
        return;
    }
    const json& d = *it;
    const std::string summary = d.value("summary", std::string{});
    const json sections = d.contains("sections") && d["sections"].is_array() ? d["sections"] : json::array();
    const bool stale = d.value("stale", false) && d.value("steering", false);
    if (summary.empty() && sections.empty() && !stale) {
        return;
    }
    ImGui::Spacing();
    muted("Last cut (this session)");
    if (!summary.empty()) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(summary.c_str());
        ImGui::PopTextWrapPos();
    }
    for (const json& s : sections) {
        const std::string label = s.value("label", std::string{});
        const std::string cut = s.value("lastCut", std::string{});
        ImGui::Text("%5.1f  %s  %s%s", s.value("startSeconds", 0.0), label.empty() ? "(unnamed)" : label.c_str(),
                    s.value("intent", std::string{}).c_str(), cut.empty() ? "" : ("  [" + cut + "]").c_str());
    }
    if (stale) {
        ImGui::PushStyleColor(ImGuiCol_Text, palette().warning);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Settings changed since this cut.");
        ImGui::PopStyleColor();
        ImGui::SameLine();
        const session::Gate gate = env_.recutGate ? env_.recutGate() : session::Gate{session::GateState::Disabled, "Not available", {}};
        if (kit::gatedButton("Re-cut", gate) && env_.recut) {
            env_.recut();
        }
    }
}

void DirectionSection::drawSpans(Clock::time_point now) {
    muted("The director's cut as spans of film time. World effects that follow the cut follow these.");
    if (!known_) {
        muted("Reading the project...");
        return;
    }
    const session::Gate gate = fields_.gate();
    if (spans_.empty()) {
        muted("No cut yet. Enable the Auto-director, or add a span.");
    }
    for (const edit::SpanRow& s : spans_) {
        ImGui::PushID(static_cast<int>(s.index));
        double due = 0.0;
        ImGui::AlignTextToFramePadding();
        ImGui::Text("%zu", s.index + 1);
        ImGui::SameLine();
        if (fields_.number("span.start." + std::to_string(s.index), "%.2f s", s.start, 0.05, 0.0, 36000.0, 84.0f, gate, now, due)) {
            const double start = edit::clampSpanStart(due, s.end);
            fields_.patch(edit::spanLabel(s, fmt::format("starts at {:.2f} s", start)), edit::spanFieldPatch(s, "start", start), now);
        }
        ImGui::SameLine();
        if (fields_.number("span.end." + std::to_string(s.index), "%.2f s", s.end, 0.05, 0.0, 36000.0, 84.0f, gate, now, due)) {
            const double end = edit::clampSpanEnd(s.start, due);
            fields_.patch(edit::spanLabel(s, fmt::format("ends at {:.2f} s", end)), edit::spanFieldPatch(s, "end", end), now);
        }
        ImGui::SameLine();
        bool travel = s.travel;
        if (fields_.checkbox("span.travel." + std::to_string(s.index), "Travels", travel, gate)) {
            fields_.patch(edit::spanLabel(s, travel ? "travels" : "stays put"), edit::spanFieldPatch(s, "travel", travel), now);
        }
        ImGui::SameLine();
        bool spot = s.spotlight;
        if (fields_.checkbox("span.spot." + std::to_string(s.index), "Spotlight", spot, gate)) {
            fields_.patch(edit::spanLabel(s, spot ? "spotlights its subject" : "no spotlight"), edit::spanFieldPatch(s, "spotlight", spot), now);
        }
        ImGui::SameLine();
        if (kit::gatedButton("Remove", gate)) {
            fields_.patch(edit::spanLabel(s, "removed"), edit::spanRemovePatch(s), now);
        }
        if (!s.subject.empty()) {
            ImGui::SameLine();
            muted(s.subject);
        }
        ImGui::PopID();
    }
    if (kit::gatedButton("Add a span at the playhead", gate)) {
        const double at = env_.playhead ? env_.playhead() : 0.0;
        fields_.patch(fmt::format("Add a shot span at {:.2f} s", at), edit::spanAddPatch(at, 4.0), now);
    }
}

} // namespace avgen::ui::workspace
