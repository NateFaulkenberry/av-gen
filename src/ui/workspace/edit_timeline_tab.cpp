#include "ui/workspace/edit_timeline_tab.hpp"

#include "ui/edit/transport_logic.hpp"
#include "ui/kit/fonts.hpp"
#include "ui/kit/icons.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/page.hpp"
#include "ui/kit/widgets.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/style.hpp"
#include "ui/theme.hpp"
#include "ui/kit/controls.hpp"

#include <fmt/format.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>

namespace avgen::ui::workspace {

namespace tool = avgen::ui::session::tool;
using nlohmann::json;

namespace {

constexpr const char* kOwned = "It comes from the sequence. Change it there.";

// A mark at the end of a row.
bool rowMark(const char* id, const char* glyph, const char* tip, const session::Gate& gate) {
    const float side = kit::metrics().fieldHeight;
    return kit::iconButton(id, glyph, tip, gate, palette().textMuted, ImVec2(side, side));
}
constexpr ImGuiTableFlags kTable = ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp;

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
    const kit::MonoScope mono;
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
    const auto wide = [](const char* label) { return kit::buttonSize(label, {.icon = kit::icon::kAdd}).x; };
    kit::Line line;
    const auto name = [&](const char* id, const std::string& usual, char* text, std::size_t size, float width) {
        ImGui::SetNextItemWidth(width);
        ImGui::InputTextWithHint(id, usual.c_str(), text, size);
    };
    // Each group stays together: it goes to the next line when it does not fit.
    const float kindWide = kit::comboWidth({"Section", "Cue"});
    line.next(110.0f + kindWide + wide("Marker") + 2.0f * line.space);
    name("##marker", edit::defaultMarkerName(view_, markerKind_ == 1), markerName_, sizeof(markerName_), 110.0f);
    line.next(kindWide);
    ImGui::SetNextItemWidth(kindWide);
    kit::combo("##kind", &markerKind_, "Section\0Cue\0");
    line.next(wide("Marker"));
    if (kit::button("Marker", {.icon = kit::icon::kAdd, .tooltip = "Add a marker at the playhead"}, av.gate(tool::sequence_add_marker))) {
        const std::string called = markerName_[0] != '\0' ? std::string(markerName_) : edit::defaultMarkerName(view_, markerKind_ == 1);
        single("Add marker " + called, tool::sequence_add_marker, edit::addMarkerArgs(playhead_, called, markerKind_ == 1), now);
        markerName_[0] = '\0';
    }
    line.gap();
    line.next(110.0f + 66.0f + wide("Shot") + 2.0f * line.space);
    name("##shot", edit::defaultShotName(view_), shotName_, sizeof(shotName_), 110.0f);
    line.next(66.0f);
    kit::number("##len", &shotLength_, 0.5f, 600.0f, "%.1f s", 66.0f, 0.1f);
    line.next(wide("Shot"));
    if (kit::button("Shot", {.icon = kit::icon::kAdd, .tooltip = "Add a shot at the playhead"}, av.gate(tool::sequence_add_shot))) {
        const std::string called = shotName_[0] != '\0' ? std::string(shotName_) : edit::defaultShotName(view_);
        single("Add shot " + called, tool::sequence_add_shot, edit::addShotArgs(playhead_, static_cast<double>(shotLength_), called), now);
        shotName_[0] = '\0';
    }
    // What a key goes on: the inspector's first row until the person types another.
    const std::string focus = env_.focusedRow ? env_.focusedRow() : std::string{};
    if (keyTargetFor_ != focus && !focus.empty() && !ImGui::IsAnyItemActive()) {
        keyTargetFor_ = focus;
        std::snprintf(keyTarget_, sizeof(keyTarget_), "%s", focus.c_str());
    }
    line.gap();
    line.next(200.0f + wide("Key") + line.space);
    name("##keytarget", "The value a key goes on", keyTarget_, sizeof(keyTarget_), 200.0f);
    line.next(wide("Key"));
    const session::Gate keyGate = av.gate(tool::sequencer_add_keyframe);
    if (kit::button("Key", {.icon = kit::icon::kAdd, .tooltip = "Keep its value now as a key at the playhead"},
                    keyGate.enabled() && keyTarget_[0] == '\0' ? session::Gate{session::GateState::Disabled, "Say which value first", {}} : keyGate)) {
        single(fmt::format("Add key on {}", keyTarget_), tool::sequencer_add_keyframe, json{{"target", std::string(keyTarget_)}, {"time", playhead_}}, now);
    }
    const kit::MonoScope mono;
    const std::string at = edit::clockText(playhead_);
    const float width = ImGui::CalcTextSize(at.c_str()).x;
    line.end(width);
    kit::words(at, palette().text);
}

void TimelineTab::drawRuler(Clock::time_point) {
    const Palette& p = palette();
    const float width = std::max(100.0f, ImGui::GetContentRegionAvail().x);
    const float height = 48.0f;
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImDrawList* list = ImGui::GetWindowDrawList();
    list->AddRectFilled(at, ImVec2(at.x + width, at.y + height), p.ground, 4.0f);
    list->AddRect(at, ImVec2(at.x + width, at.y + height), p.line, 4.0f);
    const double dur = std::max(duration_, 1.0);
    // shots: the lower band
    bool odd = false;
    for (const edit::ShotRow& s : view_.shots) {
        const float x0 = at.x + static_cast<float>(edit::rulerX(s.start, dur, width));
        const float x1 = at.x + static_cast<float>(edit::rulerX(s.end(), dur, width));
        list->AddRectFilled(ImVec2(x0, at.y + 24.0f), ImVec2(std::max(x1, x0 + 2.0f), at.y + height - 3.0f), odd ? p.raised : p.accentMuted, 2.0f);
        if (x1 - x0 > 40.0f) {
            list->PushClipRect(ImVec2(x0, at.y), ImVec2(x1, at.y + height), true);
            kit::textAt(list, x0 + 7.0f, at.y + (24.0f + height - 3.0f) * 0.5f, s.name, p.text);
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
        labelX.push_back(at.x + static_cast<float>(edit::rulerX(m.time, dur, width)) + 6.0f);
        labelW.push_back(ImGui::CalcTextSize(m.name.c_str()).x);
    }
    const std::vector<bool> labelShown = edit::rulerLabelsShown(labelX, labelW, 6.0f); // overlapping labels drop out
    for (std::size_t i = 0; i < view_.markers.size(); ++i) {
        const edit::MarkerRow& m = view_.markers[i];
        const float x = labelX[i] - 6.0f;
        list->AddLine(ImVec2(x, at.y + 2.0f), ImVec2(x, at.y + height - 2.0f), m.kind == "cue" ? p.warning : p.accent, 2.0f);
        if (labelShown[i]) {
            kit::textAt(list, x + 6.0f, at.y + 10.0f, m.name, p.text);
        }
    }
    // the playhead
    const float px = at.x + static_cast<float>(edit::rulerX(playhead_, dur, width));
    list->AddLine(ImVec2(px, at.y), ImVec2(px, at.y + height), p.playhead, 2.0f);
    list->AddRectFilled(ImVec2(px - 6.0f, at.y), ImVec2(px + 6.0f, at.y + 10.0f), p.playhead, 6.0f, ImDrawFlags_RoundCornersBottom);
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
    if (view_.shots.empty() || !ImGui::BeginTable("##shots", 6, kTable)) {
        return;
    }
    ImGui::TableSetupColumn("No.", ImGuiTableColumnFlags_WidthFixed, 26.0f);
    ImGui::TableSetupColumn("Name", ImGuiTableColumnFlags_WidthStretch, 2.0f);
    ImGui::TableSetupColumn("Start", ImGuiTableColumnFlags_WidthFixed, 92.0f);
    ImGui::TableSetupColumn("Length", ImGuiTableColumnFlags_WidthFixed, 92.0f);
    ImGui::TableSetupColumn("Scene", ImGuiTableColumnFlags_WidthStretch, 1.0f);
    ImGui::TableSetupColumn("##actions", ImGuiTableColumnFlags_WidthFixed, 2.0f * kit::metrics().fieldHeight + 4.0f);
    kit::headersRow();
    for (const edit::ShotRow& s : view_.shots) {
        ImGui::PushID(static_cast<int>(s.index));
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        kit::words(std::to_string(s.index + 1));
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
        kit::fitText(s.scene.empty() ? "-" : s.scene, palette().textMuted);
        ImGui::TableNextColumn();
        if (rowMark("Go to shot", kit::icon::kSelect, "Go to its start", env_.store->availability.gate(tool::sequencer_set_playhead)) && env_.seek) {
            env_.seek(s.start);
        }
        ImGui::SameLine(0.0f, 4.0f);
        if (rowMark("Remove shot", kit::icon::kTrash, "Remove this shot", gate)) {
            patch(fmt::format("Remove shot {}", s.name), edit::removeShotPatch(s), now);
        }
        ImGui::PopID();
    }
    ImGui::EndTable();
}

void TimelineTab::drawMarkers(Clock::time_point now) {
    const session::Gate gate = edit::wrappedGate(env_.store->availability, tool::document_patch);
    const session::Gate go = env_.store->availability.gate(tool::sequencer_set_playhead);
    for (std::size_t i = 0; i < view_.markers.size(); ++i) {
        const edit::MarkerRow& m = view_.markers[i];
        ImGui::PushID(static_cast<int>(m.index));
        const std::array<kit::RowMark, 2> marks{{{"Go to marker", kit::icon::kSelect, "Go to this time", go}, {"Remove marker", kit::icon::kTrash, "Remove this marker", gate}}};
        const int pressed = kit::listRow("##marker-row", {.name = m.name, .detail = m.kind + "   " + edit::clockText(m.time), .first = i == 0}, marks);
        if ((pressed == 0 || pressed == kit::kRowPressed) && go.enabled() && env_.seek) {
            env_.seek(m.time);
        } else if (pressed == 1) {
            patch("Remove marker " + m.name, edit::removeMarkerPatch(m), now);
        }
        ImGui::PopID();
    }
    if (view_.beatMarkers > 0) {
        kit::textRow("Beats", fmt::format("{}, found in the song", view_.beatMarkers), kit::Tone::Muted);
    }
}

void TimelineTab::drawKeys(Clock::time_point now) {
    const session::AvailabilityCache& av = env_.store->availability;
    const session::Gate moveGate = av.gate(tool::sequencer_move_key);
    const session::Gate deleteGate = av.gate(tool::sequencer_delete_key);
    const session::Gate goGate = av.gate(tool::sequencer_set_playhead);
    const session::Gate owned{session::GateState::Disabled, kOwned, {}};
    for (const edit::TrackRow& t : view_.tracks) {
        if (t.keys.empty()) {
            continue;
        }
        ImGui::PushID(static_cast<int>(t.index));
        const std::string state = fmt::format("{} key{}{}{}", t.keys.size(), t.keys.size() == 1 ? "" : "s", t.timeBase == "beats" ? ", in beats" : "",
                                              t.ownedBySequence ? ", from the sequence" : "");
        if (kit::cardPart("track", edit::trackName(t), {.text = state, .tooltip = t.target})) {
            if (ImGui::BeginTable("##keys", 4, kTable)) {
                ImGui::TableSetupColumn("Time", ImGuiTableColumnFlags_WidthFixed, 92.0f);
                ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch, 2.0f);
                ImGui::TableSetupColumn("Goes on", ImGuiTableColumnFlags_WidthStretch, 1.0f);
                ImGui::TableSetupColumn("##actions", ImGuiTableColumnFlags_WidthFixed, 2.0f * kit::metrics().fieldHeight + 4.0f);
                kit::headersRow();
                for (std::size_t k = 0; k < t.keys.size(); ++k) {
                    const edit::KeyRow& key = t.keys[k];
                    ImGui::PushID(static_cast<int>(k));
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    double due = 0.0;
                    const bool canMove = moveGate.enabled() && !t.ownedBySequence;
                    const session::Gate& why = t.ownedBySequence ? owned : moveGate;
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
                    {
                        const kit::MonoScope mono;
                        kit::fitText(key.value);
                    }
                    ImGui::TableNextColumn();
                    ImGui::AlignTextToFramePadding();
                    kit::fitText(key.interp.empty() ? "-" : key.interp, palette().textMuted);
                    ImGui::TableNextColumn();
                    if (rowMark("Go to key", kit::icon::kSelect, "Go to this key",
                                t.timeBase == "seconds" ? goGate : session::Gate{session::GateState::Disabled, "It is counted in beats", {}}) && env_.seek) {
                        env_.seek(key.time);
                    }
                    ImGui::SameLine(0.0f, 4.0f);
                    const std::string cannot = edit::deleteRefusal(t);
                    const session::Gate delGate = t.ownedBySequence ? owned
                                                  : !cannot.empty() ? session::Gate{session::GateState::Disabled, cannot, {}}
                                                                    : deleteGate;
                    if (rowMark("Delete key", kit::icon::kTrash, "Delete this key", delGate)) {
                        single(fmt::format("Delete key on {} at {}", edit::trackName(t), edit::keyTimeText(key.time, t.timeBase)), tool::sequencer_delete_key,
                               edit::deleteKeyArgs(t, key.time), now);
                    }
                    ImGui::PopID();
                }
                ImGui::EndTable();
            }
        }
        ImGui::PopID();
    }
}

void TimelineTab::draw(Clock::time_point now, double pieceDuration) {
    duration_ = pieceDuration;
    playhead_ = env_.playhead ? env_.playhead() : 0.0;
    readAll();
    view_.duration = std::max(view_.duration, pieceDuration);
    duration_ = view_.duration;
    drawAdd(now);
    if (const std::string* say = note_.live(now)) {
        kit::words(*say, note_.good ? palette().success : palette().warning);
    }
    if (!view_.haveDocument) {
        kit::muted(env_.store->availability.gate(tool::document_get).enabled() ? "Reading the project..." : "Not during a show. The timeline is read when the show stops.");
        return;
    }
    drawRuler(now);
    const auto wanted = [this](int list, const char* id) {
        if (wantedList_ == list) {
            kit::setOpen(id, true);
            ImGui::SetScrollHereY(0.0f);
        }
    };
    const auto shots = [&] {
        wanted(0, "Shots");
        if (kit::beginCard({.id = "Shots", .title = "Shots", .state = {.text = std::to_string(view_.shots.size())}})) {
            drawShots(now);
        }
        kit::endCard();
    };
    const auto markers = [&] {
        wanted(1, "Markers");
        if (kit::beginCard({.id = "Markers", .title = "Markers", .state = {.text = std::to_string(view_.markers.size())}})) {
            drawMarkers(now);
        }
        kit::endCard();
    };
    const auto keys = [&] {
        std::size_t with = 0;
        for (const edit::TrackRow& t : view_.tracks) {
            with += t.keys.empty() ? 0 : 1;
        }
        const std::size_t all = view_.totalKeys();
        wanted(2, "Keys");
        if (kit::beginCard({.id = "Keys", .title = "Keys", .state = {.text = fmt::format("{} track{}, {} key{}", with, with == 1 ? "" : "s", all, all == 1 ? "" : "s")}, .startsOpen = false})) {
            drawKeys(now);
        }
        kit::endCard();
    };
    const std::array<float, 2> shares{1.5f, 1.0f};
    if (ImGui::GetContentRegionAvail().x >= 900.0f) {
        if (kit::beginColumns("##lists", shares)) {
            shots();
            kit::nextColumn();
            markers();
            keys();
            kit::endColumns();
        }
    } else {
        shots();
        markers();
        keys();
    }
    wantedList_ = -1;
}

} // namespace avgen::ui::workspace
