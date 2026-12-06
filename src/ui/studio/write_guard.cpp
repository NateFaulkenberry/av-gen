#include "ui/studio/write_guard.hpp"

namespace avgen::ui::studio {

std::string_view editSourceName(EditSource source) {
    switch (source) {
    case EditSource::Slider: return "slider";
    case EditSource::InspectorField: return "inspector field";
    case EditSource::Gizmo: return "gizmo";
    case EditSource::UndoRedo: return "undo or redo";
    case EditSource::EditCommand: return "edit command";
    case EditSource::Timeline: return "timeline edit";
    case EditSource::SessionCall: return "session call";
    case EditSource::Read: return "read";
    case EditSource::Navigate: return "navigate";
    case EditSource::Select: return "select";
    case EditSource::Scrub: return "scrub";
    case EditSource::View: return "view";
    case EditSource::Save: return "save";
    case EditSource::Stop: return "stop";
    }
    return "edit";
}

bool isWrite(EditSource source) { return source <= EditSource::SessionCall; }

std::string writerRefusal(const AgentsSlice& agents) {
    const AgentTask* t = agents.writer();
    if (t == nullptr) {
        return {};
    }
    switch (t->phase) {
    case AgentTask::Phase::Paused: return "Claude is paused with changes open. Stop to edit.";
    case AgentTask::Phase::Held: return "Claude is holding for your decision. Stop to edit.";
    case AgentTask::Phase::Working:
    case AgentTask::Phase::Deciding: break;
    }
    return "Claude is working. Stop to edit.";
}

GuardDecision decide(EditSource source, const AgentsSlice& agents) {
    if (!isWrite(source)) {
        return {};
    }
    std::string why = writerRefusal(agents);
    if (why.empty()) {
        return {};
    }
    return {false, std::move(why)};
}

std::string writerBannerText(const AgentsSlice& agents) { return writerRefusal(agents); }

} // namespace avgen::ui::studio
