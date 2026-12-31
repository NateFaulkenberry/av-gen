#pragma once

// ADR-3424: what goes to Anthropic and what Claude can see and do, as Settings > Claude says it. Information only: a person
// agreed in the installer.

#include <string>
#include <utility>
#include <vector>

namespace avgen::ui::anthropic {

inline constexpr const char* kSentTitle = "What goes to Anthropic";
inline constexpr const char* kAbilitiesTitle = "What Claude can see and do inside AV Gen";
inline constexpr const char* kPrivacyUrl = "https://claude.ai/settings/data-privacy-controls";
inline constexpr const char* kConsumerTermsUrl = "https://www.anthropic.com/legal/consumer-terms";
inline constexpr const char* kCommercialTermsUrl = "https://www.anthropic.com/legal/commercial-terms";

// (heading, words), in order, under each title.
[[nodiscard]] const std::vector<std::pair<std::string, std::string>>& sentText();
[[nodiscard]] const std::vector<std::pair<std::string, std::string>>& abilitiesText();

} // namespace avgen::ui::anthropic
