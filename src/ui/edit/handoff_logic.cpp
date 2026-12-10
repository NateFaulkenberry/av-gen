#include "ui/edit/handoff_logic.hpp"

namespace avgen::ui::edit {

GoToPlan planGoTo(const EditorTarget& t) {
    GoToPlan plan;
    if (!t.known) {
        plan.note = "This one is not edited in Edit yet. Open Advanced to fix it.";
        return plan;
    }
    if (t.workspace != Workspace::Edit) {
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
    case Section::Modulation:
    case Section::Timeline:
    case Section::Audio:
        plan.kind = GoToPlan::Kind::ShowTab;
        plan.tab = t.section;
        break;
    default: plan.note = t.say.empty() ? "This one is not edited in Edit yet." : t.say; break;
    }
    return plan;
}

namespace {

Handoff open(Section section, SubjectKind kind, std::string subject, const char* say) {
    Handoff h;
    h.enabled = true;
    h.target.workspace = Workspace::Edit;
    h.target.section = section;
    h.target.subjectKind = kind;
    h.target.subject = std::move(subject);
    h.target.editsNow = true;
    h.target.known = true;
    h.target.say = say;
    return h;
}

Handoff refuse(const char* why) {
    Handoff h;
    h.why = why;
    return h;
}

} // namespace

Handoff editHandoff(const studio::InspectedSubject& s) {
    using Kind = studio::InspectedSubject::Kind;
    switch (s.kind) {
    case Kind::None: return refuse("Select something to edit it");
    case Kind::Scene:
        switch (s.ref.kind) {
        case SelectionRef::Kind::Node: return open(Section::Node, SubjectKind::Node, s.ref.name, "Open the node in Edit");
        case SelectionRef::Kind::Light: return open(Section::Light, SubjectKind::Light, s.ref.name, "Open the light in Edit");
        case SelectionRef::Kind::Camera: return open(Section::Camera, SubjectKind::Camera, s.ref.name, "Open the camera in Edit");
        }
        return refuse("Select something to edit it");
    case Kind::Element:
        if (s.element == "environment") {
            return open(Section::Environment, SubjectKind::None, {}, "Open the environment in Edit");
        }
        if (s.element == "camera") {
            return open(Section::Camera, SubjectKind::Camera, {}, "Open the camera in Edit");
        }
        return refuse("This is edited in Advanced, in the World panel");
    case Kind::Stem: return open(Section::Audio, SubjectKind::Stem, s.id, "Open the stem in Edit's Audio tab");
    case Kind::Asset: return refuse("Files are not edited here. Select an object that uses it.");
    case Kind::Result: return refuse("A result is reviewed in Create");
    }
    return refuse("Select something to edit it");
}

} // namespace avgen::ui::edit
