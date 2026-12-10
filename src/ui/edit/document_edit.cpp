#include "ui/edit/document_edit.hpp"

#include "ui/kit/property_row_logic.hpp"
#include "ui/session/gesture_transaction.hpp"
#include "ui/session/tool_ids.gen.hpp"

#include <span>

namespace avgen::ui::edit {

namespace tool = avgen::ui::session::tool;
using nlohmann::json;

session::Gate wrappedGate(const session::AvailabilityCache& availability, const session::ToolId& writer) {
    const session::ToolId tools[] = {tool::transaction_begin, writer};
    return availability.gate(std::span<const session::ToolId>(tools));
}

EditOutcome DocumentEditor::refused(const std::string& label, const session::Gate& gate) {
    EditOutcome out;
    out.say = kit::refusalNotice(label, gate.reason, gate.retry);
    say_ = out.say;
    return out;
}

EditOutcome DocumentEditor::failed(const std::string& label, const std::optional<ai::ToolError>& error) {
    EditOutcome out;
    out.say = kit::refusalNotice(label, error ? error->message : std::string("refused"), error ? error->recovery : std::string{});
    say_ = out.say;
    return out;
}

EditOutcome DocumentEditor::patch(const session::Gate& gate, const std::string& label, json ops,
                                  const std::vector<std::string>& defaultRoutesFor) {
    if (!gate.enabled()) {
        return refused(label, gate);
    }
    session::GestureTransaction g(*client_, label);
    if (!g.begin()) {
        return failed(label, g.error());
    }
    session::CallSpec spec;
    spec.route = session::Route::Inline;
    spec.transaction = g.transactionId();
    json args{{"document", "project"}, {"patch", std::move(ops)}};
    if (!defaultRoutesFor.empty()) {
        args["defaultRoutesFor"] = defaultRoutesFor;
    }
    const session::CallHandle h = client_->call(tool::document_patch, std::move(args), std::move(spec));
    if (!h.result().success) {
        (void)g.cancel();
        return failed(label, h.result().error);
    }
    const api::CallResult done = g.commit();
    if (!done.success) {
        return failed(label, done.error);
    }
    EditOutcome out;
    out.ok = true;
    out.result = h.result().result;
    say_.clear();
    return out;
}

bool DocumentEditor::single(const session::Gate& gate, const std::string& label, const session::ToolId& writer, json args,
                            std::function<void(const EditOutcome&)> onDone) {
    if (!gate.enabled()) {
        const EditOutcome out = refused(label, gate);
        if (onDone) {
            onDone(out);
        }
        return false;
    }
    session::CallSpec spec;
    spec.onDone = [this, label, onDone = std::move(onDone)](const api::CallResult& result) {
        EditOutcome out;
        if (result.success) {
            out.ok = true;
            out.result = result.result;
            say_.clear();
        } else {
            out = failed(label, result.error);
        }
        if (onDone) {
            onDone(out);
        }
    };
    (void)client_->call(writer, std::move(args), std::move(spec));
    return true;
}

} // namespace avgen::ui::edit
