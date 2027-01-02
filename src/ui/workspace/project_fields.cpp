#include "ui/workspace/project_fields.hpp"

#include "ui/kit/widgets.hpp"
#include "ui/session/tool_ids.gen.hpp"
#include "ui/theme.hpp"
#include "ui/kit/controls.hpp"
#include "ui/kit/page.hpp"

#include <imgui.h>
#include <imgui_internal.h>

namespace avgen::ui::workspace {

namespace tool = avgen::ui::session::tool;
using nlohmann::json;

session::Gate ProjectFields::gate() const { return edit::wrappedGate(*availability_, tool::document_patch); }

edit::EditOutcome ProjectFields::patch(const std::string& label, json ops, Clock::time_point now) {
    edit::EditOutcome out;
    if (ops.is_array() && ops.empty()) {
        return out;
    }
    out = editor_.patch(gate(), label, std::move(ops));
    note_.set(out.ok ? label + ". Cmd+Z takes it back." : out.say, out.ok, now);
    return out;
}

bool ProjectFields::number(const std::string& id, const char* format, double current, double speed, double lo, double hi,
                           float width, const session::Gate& gate, Clock::time_point now, double& committed) {
    return held(id, current, gate, now, committed, [&](float& v) {
        ImGui::SetNextItemWidth(width);
        return ImGui::DragFloat(("##" + id).c_str(), &v, static_cast<float>(speed), static_cast<float>(lo), static_cast<float>(hi), format);
    });
}

bool ProjectFields::slider(const std::string& id, const char* format, double current, double lo, double hi, const session::Gate& gate,
                           Clock::time_point now, double& committed) {
    return held(id, current, gate, now, committed, [&](float& v) {
        return kit::slider(("##" + id).c_str(), &v, static_cast<float>(lo), static_cast<float>(hi), format);
    });
}

bool ProjectFields::held(const std::string& id, double current, const session::Gate& gate, Clock::time_point now, double& committed,
                         const std::function<bool(float&)>& draw) {
    const bool enabled = gate.enabled();
    const double shown = fields_.shown(id, current, now);
    auto v = static_cast<float>(shown);
    ImGui::BeginDisabled(!enabled);
    const bool changed = draw(v);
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
        fields_.cancel(id); // Esc: nothing is committed, the value goes back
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

bool ProjectFields::checkbox(const std::string& id, const char* label, bool& value, const session::Gate& gate) {
    const bool enabled = gate.enabled();
    ImGui::BeginDisabled(!enabled);
    bool next = value;
    const bool clicked = kit::check((std::string(label) + "##" + id).c_str(), &next);
    ImGui::EndDisabled();
    if (!enabled && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        kit::gateTooltip(gate);
    }
    if (clicked) {
        value = next;
    }
    return clicked;
}

void ProjectFields::drawNote(Clock::time_point now, float indent) {
    if (const std::string* say = note_.live(now)) {
        if (indent > 0.0f) {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + indent);
        }
        ImGui::PushStyleColor(ImGuiCol_Text, note_.good ? palette().success : palette().warning);
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(say->c_str());
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
    }
}

void ProjectFields::reset() {
    editor_.clear();
    note_ = {};
}

} // namespace avgen::ui::workspace
