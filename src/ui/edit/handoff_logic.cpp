#include "ui/edit/handoff_logic.hpp"

namespace avgen::ui::edit {

GoToPlan planGoTo(const EditorTarget& t) {
    GoToPlan plan;
    if (!t.known) {
        plan.note = "This cannot be edited in Inspect. Open Advanced to change it.";
        return plan;
    }
    if (t.workspace == Workspace::Advanced && t.section == Section::Modulation) {
        plan.kind = GoToPlan::Kind::OpenModulation;
        plan.name = t.index ? std::to_string(*t.index) : std::string{};
        plan.note = t.say;
        return plan;
    }
    if (t.workspace != Workspace::Inspect) {
        plan.kind = GoToPlan::Kind::OpenWorkspace;
        plan.workspace = t.workspace;
        plan.note = t.say;
        return plan;
    }
    switch (t.section) {
    case Section::Node:
        if (t.subject.empty()) {
            plan.note = "Could not tell which object this is about.";
        } else {
            plan.kind = GoToPlan::Kind::SelectNode;
            plan.name = t.subject;
        }
        break;
    case Section::Light:
        if (t.subject.empty()) {
            plan.note = "Could not tell which light this is about.";
        } else {
            plan.kind = GoToPlan::Kind::SelectLight;
            plan.name = t.subject;
        }
        break;
    case Section::Environment: plan.kind = GoToPlan::Kind::SelectEnvironment; break;
    case Section::Effects:
        // A stack is shown under what owns it: the World's is under the Environment. Which owner a bare pointer means is
        // not known, so the note says where the others are.
        plan.kind = GoToPlan::Kind::SelectEnvironment;
        plan.note = "The World's effects are shown. An object's, a light's and the camera's are under each.";
        break;
    case Section::Camera: plan.kind = GoToPlan::Kind::SelectCamera; break;
    case Section::Parameters:
        plan.kind = GoToPlan::Kind::FocusParameter;
        plan.name = t.subject;
        break;
    case Section::Assets:
        // An asset's detail is Inspect's own Assets tab: Studio shows Inspect.
        plan.kind = GoToPlan::Kind::OpenWorkspace;
        plan.workspace = Workspace::Inspect;
        plan.note = t.say;
        break;
    case Section::Timeline:
    case Section::Audio:
        plan.kind = GoToPlan::Kind::ShowTab;
        plan.tab = t.section;
        break;
    default: plan.note = t.say.empty() ? "This cannot be edited in Inspect." : t.say; break;
    }
    return plan;
}

} // namespace avgen::ui::edit
