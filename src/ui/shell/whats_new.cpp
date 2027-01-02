#include "ui/shell/whats_new.hpp"

#include "ui/kit/kit_logic.hpp"
#include "ui/kit/layout.hpp"
#include "ui/kit/tokens.hpp"
#include "ui/shell/about.hpp"

#include <imgui.h>

#include <algorithm>
#include <cfloat>
#include <cmath>

namespace avgen::ui::shell {

namespace {
constexpr const char* kModal = "whats-new";
constexpr const char* kSheet = "What's New##whats-new";
constexpr float kWidth = 520.0f;
} // namespace

void WhatsNewDialog::open(std::vector<WhatsNewEntry> entries, std::string before) {
    entries_ = std::move(entries);
    before_ = std::move(before);
    wanted_ = true;
}

void WhatsNewDialog::draw(kit::ModalPolicy& modals) {
    if (!kit::beginDialog(&modals, kModal, kSheet, wanted_, kWidth, "What's new")) {
        return;
    }
    // The list knows its height a few frames after it opens; the dialog is centred with the height it then has.
    frames_ = ImGui::IsWindowAppearing() ? 0 : frames_ + 1;
    if (frames_ < 5) {
        const ImVec2 middle = ImGui::GetMainViewport()->GetCenter();
        const ImVec2 size = ImGui::GetWindowSize();
        ImGui::SetWindowPos(ImVec2(std::floor(middle.x - size.x * 0.5f), std::floor(middle.y - size.y * 0.5f)));
    }
    // Said, not left to the dialog: it fits itself to its content, and lines that wrap would make it ever narrower.
    const float wide = kWidth - 2.0f * (kit::metrics().dialogPadX + kit::metrics().cardPad);
    kit::beginDialogCard();
    if (entries_.empty()) {
        ImGui::Dummy(ImVec2(wide, 0.0f));
        kit::muted("This copy has no list of changes. A downloaded AV Gen has one.", true);
    } else {
        // As tall as its lines, up to a little over half the window; then it scrolls.
        const float most = std::max(120.0f, ImGui::GetMainViewport()->WorkSize.y * 0.55f);
        ImGui::SetNextWindowSizeConstraints(ImVec2(0.0f, 0.0f), ImVec2(FLT_MAX, most));
        if (ImGui::BeginChild("##changes", ImVec2(wide, 0.0f), ImGuiChildFlags_AutoResizeY)) {
            std::string shown;
            bool crossed = before_.empty() || compareVersions(entries_.front().version, before_).value_or(0) <= 0;
            for (const WhatsNewEntry& e : entries_) {
                if (!crossed && compareVersions(e.version, before_).value_or(0) <= 0) {
                    crossed = true;
                    kit::gap(kit::Gap::Section);
                    ImGui::Separator();
                    kit::caption("Already in " + before_ + ", the version you had before");
                }
                if (e.version != shown) {
                    if (!shown.empty()) {
                        kit::gap(kit::Gap::Group);
                    }
                    shown = e.version;
                    kit::strong(e.version);
                    ImGui::SameLine();
                    kit::muted(dayInWords(e.date));
                }
                ImGui::TextWrapped("%s", e.text.c_str());
            }
        }
        ImGui::EndChild();
    }
    kit::endDialogCard();
    const kit::DialogButton buttons[] = {{"Close", kit::ButtonRole::Cancel, session::Gate::ok()}};
    const bool close = kit::dialogFooter(buttons) == 0;
    if (close) {
        wanted_ = false;
    }
    kit::endDialog(&modals, kModal, close);
}

} // namespace avgen::ui::shell
