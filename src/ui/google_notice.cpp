#include "ui/google_notice.hpp"

#include "app/gemini_account.hpp"
#include "ui/kit/layout.hpp"

#include <imgui.h>

namespace avgen::ui {

void googleNotice() {
    kit::strong(app::gemini::kNoticeTitle);
    for (const auto& [heading, words] : app::gemini::noticeText()) {
        ImGui::Spacing();
        kit::strong(heading.c_str());
        ImGui::TextWrapped("%s", words.c_str());
    }
    ImGui::Spacing();
}

} // namespace avgen::ui
