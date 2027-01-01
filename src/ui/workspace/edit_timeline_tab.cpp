#include "ui/workspace/edit_timeline_tab.hpp"

#include "ui/edit/transport_logic.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"
#include "ui/kit/controls.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cfloat>
#include <cmath>

namespace avgen::ui::workspace {

namespace tool = avgen::ui::session::tool;
using nlohmann::json;

namespace {

void muted(std::string_view text) {
    ImGui::PushStyleColor(ImGuiCol_Text, palette().textMuted);
    ImGui::TextUnformatted(text.data(), text.data() + text.size());
    ImGui::PopStyleColor();
}

bool seekLink(const std::string& text) {
    const bool hit = ImGui::SmallButton(text.c_str());
    if (ImGui::IsItemHovered()) {
        tooltipUnformatted("Go to this time");
    }
    return hit;
}

} // namespace

TimelineTab::TimelineTab(TabEnv env) : env_(std::move(env)), editor_(*env_.client) {}

void TimelineTab::reset() {
    parsed_.reset();
    view_ = {};
    tracksParsed_.reset();
    sequence_ = {};
    tracks_.clear();
    editor_.clear();
}

void TimelineTab::readAll() {
    session::ReadCache& cache = *env_.cache;
    const session::RevisionKey key = cache.key();
    // The keys: `sequencer.get_state {keys: true}` (ADR-2434), a Read the live policy allows in a show.
    const auto state = cache.read(tool::sequencer_get_state, json{{"keys", true}}, session::Refetch::OnProject);
    tracks_ = tracksParsed_.get(state, key, [](const json& r) { return edit::parseTracks(r); });
    // The shots and markers: the document is a whole-document read the live policy never allows in a show: the last
    // answer stays, the edits are gated.
    if (env_.store->availability.gate(tool::document_get).enabled()) {
        const auto read = cache.read(tool::document_get, json{{"document", "project"}}, session::Refetch::OnProject);
        sequence_ = parsed_.get(read, key, [&](const json& r) { return edit::parseSequence(r, duration_); });
    }
    view_ = edit::mergeTimeline(sequence_, tracks_, duration_);
}

void TimelineTab::patch(const std::string& label, json ops, Clock::time_point now) {
    const session::Gate gate = edit::wrappedGate(env_.store->availability, tool::document_patch);
    const edit::EditOutcome out = editor_.patch(gate, label, std::move(ops));
    note_.set(out.ok ? label + ". Cmd+Z takes it back." : out.say, out.ok, now);
}

void TimelineTab::single(const std::string& label, const session::ToolId& writer, json args, Clock::time_point now) {
    const session::Gate gate = env_.store->availability.gate(writer);
    (void)editor_.single(gate, label, writer, std::move(args), [this, label](const edit::EditOutcome& out) {
        note_.set(out.ok ? label + ". Cmd+Z takes it back." : out.say, out.ok, Clock::now());
    });
}

bool TimelineTab::field(const std::string& id, const char* format, double current, double speed, double lo, double hi, bool enabled,
                        const session::Gate& gate, Clock::time_point now, double& committed) {
    const double shown = fields_.shown(id, current, now);
    auto v = static_cast<float>(shown);
    ImGui::BeginDisabled(!enabled);
    ImGui::SetNextItemWidth(-FLT_MIN);
    const bool changed = ImGui::DragFloat(("##" + id).c_str(), &v, static_cast<float>(speed), static_cast<float>(lo),
                                          static_cast<float>(hi), format);
    const bool activated = ImGui::IsItemActivated();
    const bool deactivated = ImGui::IsItemDeactivated();
    ImGui::EndDisabled();
    if (!enabled && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        kit::gateTooltip(gate);
    }
    if (activated) {
        fields_.begin(id, current);
    }
    if (changed) {
        fields_.move(id, static_cast<double>(v));
    }
    if (fields_.editing() == id && ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        fields_.cancel(id);
        ImGui::ClearActiveID();
        return false;
    }
    if (deactivated) {
        if (const auto due = fields_.end(id, current, now)) {
            committed = *due;
            return true;
        }
    }
    return false;
}

void TimelineTab::drawAdd(Clock::time_point now) {
    const session::AvailabilityCache& av = env_.store->availability;
    ImGui::AlignTextToFramePadding();
    muted("Add at the playhead");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(110.0f);
    ImGui::InputTextWithHint("##marker", edit::defaultMarkerName(view_, markerKind_ == 1).c_str(), markerName_, sizeof(markerName_));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(80.0f);
    kit::combo("##kind", &markerKind_, "Section\0Cue\0");
    ImGui::SameLine();
    if (kit::gatedButton("+ Marker", av.gate(tool::sequence_add_marker))) {
        const std::string name = markerName_[0] != '\0' ? std::string(markerName_) : edit::defaultMarkerName(view_, markerKind_ == 1);
        single("Add marker " + name, tool::sequence_add_marker, edit::addMarkerArgs(playhead_, name, markerKind_ == 1), now);
        markerName_[0] = '\0';
    }
    // Each group wraps to its own line when the panel is too narrow to hold it, so no control is cut off.
    ImGui::SameLine(0.0f, 20.0f);
    if (ImGui::GetContentRegionAvail().x < 300.0f) {
        ImGui::NewLine();
    }
    ImGui::SetNextItemWidth(110.0f);
    ImGui::InputTextWithHint("##shot", edit::defaultShotName(view_).c_str(), shotName_, sizeof(shotName_));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(70.0f);
    ImGui::DragFloat("##len", &shotLength_, 0.1f, 0.5f, 600.0f, "%.1f s");
    ImGui::SameLine();
    if (kit::gatedButton("+ Shot", av.gate(tool::sequence_add_shot))) {
        const std::string name = shotName_[0] != '\0' ? std::string(shotName_) : edit::defaultShotName(view_);
        single("Add shot " + name, tool::sequence_add_shot, edit::addShotArgs(playhead_, static_cast<double>(shotLength_), name), now);
        shotName_[0] = '\0';
    }
    ImGui::SameLine(0.0f, 20.0f);
    if (ImGui::GetContentRegionAvail().x < 300.0f) {
        ImGui::NewLine();
    }
    // The parameter a key goes on: the inspector's first row until the person types another.
    const std::string focus = env_.focusedRow ? env_.focusedRow() : std::string{};
    if (keyTargetFor_ != focus && !focus.empty() && !ImGui::IsAnyItemActive()) {
        keyTargetFor_ = focus;
        std::snprintf(keyTarget_, sizeof(keyTarget_), "%s", focus.c_str());
    }
    ImGui::SetNextItemWidth(220.0f);
    ImGui::InputTextWithHint("##keytarget", "parameter path", keyTarget_, sizeof(keyTarget_));
    ImGui::SameLine();
    if (kit::gatedButton("+ Key", av.gate(tool::sequencer_add_keyframe)) && keyTarget_[0] != '\0') {
        single(fmt::format("Add key on {}", keyTarget_), tool::sequencer_add_keyframe, json{{"target", std::string(keyTarget_)}, {"time", playhead_}}, now);
    }
}

void TimelineTab::drawRuler(Clock::time_point) {
    const Palette& p = palette();
    const float width = std::max(100.0f, ImGui::GetContentRegionAvail().x);
    const float height = 46.0f;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImDrawList* list = ImGui::GetWindowDrawList();
    list->AddRectFilled(at, ImVec2(at.x + width, at.y + height), p.lane, 3.0f);
    const double dur = std::max(duration_, 1.0);
    // shots: the lower band
    bool odd = false;
    for (const edit::ShotRow& s : view_.shots) {
        const float x0 = at.x + static_cast<float>(edit::rulerX(s.start, dur, width));
        const float x1 = at.x + static_cast<float>(edit::rulerX(s.end(), dur, width));
        list->AddRectFilled(ImVec2(x0, at.y + 24.0f), ImVec2(std::max(x1, x0 + 2.0f), at.y + height - 3.0f), odd ? p.raised : p.accentMuted, 2.0f);
        if (x1 - x0 > 40.0f) {
            list->PushClipRect(ImVec2(x0, at.y), ImVec2(x1, at.y + height), true);
            list->AddText(ImVec2(x0 + 4.0f, at.y + 26.0f), p.text, s.name.c_str());
            list->PopClipRect();
        }
        odd = !odd;
    }
    // keys: dots along the top
    for (const edit::TrackRow& t : view_.tracks) {
        if (t.timeBase != "seconds") {
            continue;
        }
        for (const edit::KeyRow& k : t.keys) {
            const float x = at.x + static_cast<float>(edit::rulerX(k.time, dur, width));
            list->AddCircleFilled(ImVec2(x, at.y + 18.0f), 2.0f, p.textMuted);
        }
    }
    // markers: lines with names
    std::vector<float> labelX;
    std::vector<float> labelW;
    for (const edit::MarkerRow& m : view_.markers) {
        labelX.push_back(at.x + static_cast<float>(edit::rulerX(m.time, dur, width)) + 3.0f);
        labelW.push_back(ImGui::CalcTextSize(m.name.c_str()).x);
    }
    const std::vector<bool> labelShown = edit::rulerLabelsShown(labelX, labelW, 6.0f); // overlapping labels drop out
    for (std::size_t i = 0; i < view_.markers.size(); ++i) {
        const edit::MarkerRow& m = view_.markers[i];
        const float x = labelX[i] - 3.0f;
        list->AddLine(ImVec2(x, at.y + 2.0f), ImVec2(x, at.y + height - 2.0f), m.kind == "cue" ? p.warning : p.accent, 1.5f);
        if (labelShown[i]) {
            list->AddText(ImVec2(x + 3.0f, at.y + 1.0f), p.text, m.name.c_str());
        }
    }
    // the playhead
    const float px = at.x + static_cast<float>(edit::rulerX(playhead_, dur, width));
    list->AddLine(ImVec2(px, at.y), ImVec2(px, at.y + height), p.playhead, 2.0f);
    ImGui::InvisibleButton("##ruler", ImVec2(width, height));
    if (ImGui::IsItemActive() && ImGui::IsMouseDown(0) && env_.seek) {
        env_.seek(edit::rulerSeconds(ImGui::GetIO().MousePos.x - at.x, dur, width));
    }
    if (ImGui::IsItemHovered()) {
        tooltipUnformatted(edit::clockText(edit::rulerSeconds(ImGui::GetIO().MousePos.x - at.x, dur, width)).c_str());
    }
}

void TimelineTab::drawShots(Clock::time_point now) {
    const session::Gate gate = edit::wrappedGate(env_.store->availability, tool::document_patch);
    if (view_.shots.empty()) {
        muted("No shots. Add one at the playhead above.");
        return;
    }
    constexpr ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerV;
    if (!ImGui::BeginTable("##shots", 6, flags)) {
        return;
    }
    ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthFixed, 28.0f);
    ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 2.0f);
    ImGui::TableSetupColumn("Start", ImGuiTableColumnFlags_WidthStretch, 1.4f);
    ImGui::TableSetupColumn("Length", ImGuiTableColumnFlags_WidthStretch, 1.4f);
    ImGui::TableSetupColumn("Scene", ImGuiTableColumnFlags_WidthStretch, 1.2f);
    ImGui::TableSetupColumn("##actions", ImGuiTableColumnFlags_WidthFixed, 150.0f);
    ImGui::TableHeadersRow();
    for (const edit::ShotRow& s : view_.shots) {
        ImGui::PushID(static_cast<int>(s.index));
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::Text("%zu", s.index + 1);
        ImGui::TableNextColumn();
        char buf[96];
        std::snprintf(buf, sizeof(buf), "%s", s.name.c_str());
        ImGui::BeginDisabled(!gate.enabled());
        ImGui::SetNextItemWidth(-FLT_MIN);
        const bool typed = ImGui::InputText("##name", buf, sizeof(buf), ImGuiInputTextFlags_EnterReturnsTrue);
        const bool left = ImGui::IsItemDeactivatedAfterEdit();
        ImGui::EndDisabled();
        if (!gate.enabled() && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            kit::gateTooltip(gate);
        }
        if ((typed || left) && s.name != buf) {
            const json value = std::string(buf);
            if (const std::string why = edit::shotFieldRefusal("name", value); !why.empty()) {
                note_.set(why, false, now);
            } else {
                patch(fmt::format("Rename shot {} to {}", s.index + 1, buf), edit::shotFieldPatch(s, "name", value), now);
            }
        }
        double due = 0.0;
        ImGui::TableNextColumn();
        if (field(fmt::format("shot.start.{}", s.index), "%.2f s", s.start, 0.05, 0.0, 36000.0, gate.enabled(), gate, now, due)) {
            const json value = std::round(due * 1000.0) / 1000.0;
            if (const std::string why = edit::shotFieldRefusal("start", value); !why.empty()) {
                note_.set(why, false, now);
            } else {
                patch(fmt::format("Shot {} start {:.2f} s", s.index + 1, due), edit::shotFieldPatch(s, "start", value), now);
            }
        }
        ImGui::TableNextColumn();
        if (field(fmt::format("shot.length.{}", s.index), "%.2f s", s.duration, 0.05, 0.1, 36000.0, gate.enabled(), gate, now, due)) {
            const json value = std::round(due * 1000.0) / 1000.0;
            if (const std::string why = edit::shotFieldRefusal("duration", value); !why.empty()) {
                note_.set(why, false, now);
            } else {
                patch(fmt::format("Shot {} length {:.2f} s", s.index + 1, due), edit::shotFieldPatch(s, "duration", value), now);
            }
        }
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        muted(s.scene.empty() ? "-" : s.scene);
        ImGui::TableNextColumn();
        if (kit::gatedButton("Go to", env_.store->availability.gate(tool::sequencer_set_playhead)) && env_.seek) {
            env_.seek(s.start);
        }
        ImGui::SameLine();
        if (kit::gatedButton("Remove", gate)) {
            patch(fmt::format("Remove shot {}", s.name), edit::removeShotPatch(s), now);
        }
        ImGui::PopID();
    }
    ImGui::EndTable();
}

void TimelineTab::drawMarkers(Clock::time_point now) {
    const session::Gate gate = edit::wrappedGate(env_.store->availability, tool::document_patch);
    if (view_.markers.empty()) {
        muted(view_.beatMarkers > 0 ? fmt::format("No section or cue markers ({} beat markers come from the analysis).", view_.beatMarkers)
                                    : std::string("No markers. Add one at the playhead above."));
        return;
    }
    constexpr ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerV;
    if (!ImGui::BeginTable("##markers", 4, flags)) {
        return;
    }
    ImGui::TableSetupColumn("Time", ImGuiTableColumnFlags_WidthStretch, 1.2f);
    ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 3.0f);
    ImGui::TableSetupColumn("Kind", ImGuiTableColumnFlags_WidthStretch, 1.0f);
    ImGui::TableSetupColumn("##actions", ImGuiTableColumnFlags_WidthFixed, 80.0f);
    ImGui::TableHeadersRow();
    for (const edit::MarkerRow& m : view_.markers) {
        ImGui::PushID(static_cast<int>(m.index));
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        if (seekLink(edit::clockText(m.time)) && env_.seek) {
            env_.seek(m.time);
        }
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(m.name.c_str());
        ImGui::TableNextColumn();
        muted(m.kind);
        ImGui::TableNextColumn();
        if (kit::gatedButton("Remove", gate)) {
            patch("Remove marker " + m.name, edit::removeMarkerPatch(m), now);
        }
        ImGui::PopID();
    }
    ImGui::EndTable();
}

void TimelineTab::drawKeys(Clock::time_point now) {
    const session::AvailabilityCache& av = env_.store->availability;
    const session::Gate moveGate = av.gate(tool::sequencer_move_key);
    const session::Gate deleteGate = av.gate(tool::sequencer_delete_key);
    bool any = false;
    for (const edit::TrackRow& t : view_.tracks) {
        if (t.keys.empty()) {
            continue;
        }
        any = true;
        const std::string title = fmt::format("{}  ({} keys, {}){}", edit::trackName(t),
                                              t.keys.size(), t.timeBase, t.ownedBySequence ? "  from the sequence" : "");
        ImGui::PushID(static_cast<int>(t.index));
        const bool open = ImGui::TreeNode(title.c_str());
        if (ImGui::IsItemHovered()) {
            tooltipUnformatted(t.target.c_str());
        }
        if (open) {
            if (t.ownedBySequence) {
                muted("The installed sequence owns this track and replaces its keys when it is installed again. Edit "
                      "the shots instead.");
            }
            if (ImGui::BeginTable("##keys", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerV)) {
                ImGui::TableSetupColumn("Time", ImGuiTableColumnFlags_WidthStretch, 1.6f);
                ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch, 2.0f);
                ImGui::TableSetupColumn("Leaves by", ImGuiTableColumnFlags_WidthStretch, 1.0f);
                ImGui::TableSetupColumn("##go", ImGuiTableColumnFlags_WidthFixed, 60.0f);
                ImGui::TableSetupColumn("##delete", ImGuiTableColumnFlags_WidthFixed, 70.0f);
                for (std::size_t k = 0; k < t.keys.size(); ++k) {
                    const edit::KeyRow& key = t.keys[k];
                    ImGui::PushID(static_cast<int>(k));
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    double due = 0.0;
                    const bool canMove = moveGate.enabled() && !t.ownedBySequence;
                    const session::Gate& why = t.ownedBySequence ? session::Gate{session::GateState::Disabled, "The installed sequence owns this track", {}} : moveGate;
                    if (field(fmt::format("key.{}.{}", t.index, k), t.timeBase == "beats" ? "%.3f beats" : "%.3f s", key.time, 0.01, 0.0, 36000.0,
                              canMove, why, now, due)) {
                        const double to = std::round(due * 1000.0) / 1000.0;
                        if (const std::string refusal = edit::moveRefusal(t, key.time, to); !refusal.empty()) {
                            note_.set(refusal, false, now);
                        } else {
                            single(fmt::format("Move key on {} to {}", edit::trackName(t), edit::keyTimeText(to, t.timeBase)), tool::sequencer_move_key,
                                   edit::moveKeyArgs(t, key.time, to), now);
                        }
                    }
                    ImGui::TableNextColumn();
                    ImGui::AlignTextToFramePadding();
                    kit::monoText(key.value);
                    ImGui::TableNextColumn();
                    muted(key.interp.empty() ? "-" : key.interp);
                    ImGui::TableNextColumn();
                    if (kit::gatedButton("Go to", av.gate(tool::sequencer_set_playhead)) && env_.seek && t.timeBase == "seconds") {
                        env_.seek(key.time);
                    }
                    ImGui::TableNextColumn();
                    const std::string cannot = edit::deleteRefusal(t);
                    const session::Gate delGate = t.ownedBySequence ? session::Gate{session::GateState::Disabled, "The installed sequence owns this track", {}}
                                                  : !cannot.empty() ? session::Gate{session::GateState::Disabled, cannot, {}}
                                                                    : deleteGate;
                    if (kit::gatedButton("Delete", delGate)) {
                        single(fmt::format("Delete key on {} at {}", edit::trackName(t), edit::keyTimeText(key.time, t.timeBase)), tool::sequencer_delete_key,
                               edit::deleteKeyArgs(t, key.time), now);
                    }
                    ImGui::PopID();
                }
                ImGui::EndTable();
            }
            ImGui::TreePop();
        }
        ImGui::PopID();
    }
    if (!any) {
        muted("No keys. Add one at the playhead above, or from a row's menu in the inspector.");
    }
}

void TimelineTab::draw(Clock::time_point now, double pieceDuration) {
    const kit::LowControls low;
    duration_ = pieceDuration;
    playhead_ = env_.playhead ? env_.playhead() : 0.0;
    readAll();
    view_.duration = std::max(view_.duration, pieceDuration);
    duration_ = view_.duration;
    drawAdd(now);
    if (const std::string* say = note_.live(now)) {
        ImGui::PushStyleColor(ImGuiCol_Text, note_.good ? palette().success : palette().warning);
        ImGui::TextUnformatted(say->c_str());
        ImGui::PopStyleColor();
    }
    if (!view_.haveDocument) {
        muted(env_.store->availability.gate(tool::document_get).enabled() ? "Reading the project..." : "Not during a show: the timeline is read when the show stops.");
        return;
    }
    drawRuler(now);
    if (ImGui::BeginTabBar("##timeline.lists")) {
        if (ImGui::BeginTabItem(fmt::format("Shots ({})###shots", view_.shots.size()).c_str(), nullptr, wantedList_ == 0 ? ImGuiTabItemFlags_SetSelected : 0)) {
            drawShots(now);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem(fmt::format("Markers ({})###markers", view_.markers.size()).c_str(), nullptr, wantedList_ == 1 ? ImGuiTabItemFlags_SetSelected : 0)) {
            drawMarkers(now);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem(fmt::format("Keys ({})###keys", view_.totalKeys()).c_str(), nullptr, wantedList_ == 2 ? ImGuiTabItemFlags_SetSelected : 0)) {
            drawKeys(now);
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
        wantedList_ = -1;
    }
}

} // namespace avgen::ui::workspace
