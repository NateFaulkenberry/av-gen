#include "ui/shell/about.hpp"

#include "ui/kit/kit_logic.hpp"
#include "ui/kit/layout.hpp"
#include "ui/theme.hpp"

#include <imgui.h>

namespace avgen::ui::shell {

namespace {
constexpr const char* kModal = "about";
constexpr const char* kSheet = "About AV Gen##about";

void muted(const std::string& text) {
    ImGui::PushStyleColor(ImGuiCol_Text, palette().textMuted);
    ImGui::TextWrapped("%s", text.c_str());
    ImGui::PopStyleColor();
}
} // namespace

void AboutDialog::draw(kit::ModalPolicy& modals, const AboutFacts& facts) {
    if (!kit::beginDialog(&modals, kModal, kSheet, wanted_, 420.0f)) {
        return;
    }
    kit::title("AV Gen " + facts.version);
    muted(aboutBuiltFrom(facts));
    if (const std::string note = aboutVersionNote(facts.version); !note.empty()) {
        muted(note);
    }
    if (!facts.system.empty()) {
        muted(facts.system);
    }
    const kit::DialogButton buttons[] = {
        {"Copy Details", kit::ButtonRole::Secondary, session::Gate::ok()},
        {"Close", kit::ButtonRole::Cancel, session::Gate::ok()},
    };
    const int pressed = kit::dialogFooter(buttons);
    if (pressed == 0) {
        ImGui::SetClipboardText(aboutReport(facts).c_str());
    }
    const bool close = pressed == 1;
    if (close) {
        wanted_ = false;
    }
    kit::endDialog(&modals, kModal, close);
}

} // namespace avgen::ui::shell
