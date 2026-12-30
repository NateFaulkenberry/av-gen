#pragma once

namespace avgen::ui {

// ADR-3400: what goes to Google, in the words of `app::gemini::noticeText`, into the current window. Create shows it before the
// first message and Settings > Gemini always.
void googleNotice();

} // namespace avgen::ui
