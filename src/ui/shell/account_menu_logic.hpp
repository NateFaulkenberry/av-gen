#pragma once

// The project bar's Claude account menu (ADR-2298; programme 114 C0.1): what it says, built from the accounts model
// with no ImGui, so the CPU suite checks the words. The shell draws it (shell.cpp) from `AccountMenu`, and Settings >
// Claude uses the same tones so a state reads the same in both places.

#include "app/claude_accounts.hpp"
#include "app/gemini_account.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace avgen::ui::shell {

// What a state means, for colour: the theme's role is chosen from it (shell.cpp, settings_panel.cpp).
enum class AccountTone : std::uint8_t { Muted, Good, Warning, Error, Busy };
[[nodiscard]] AccountTone accountTone(app::claude::AccountState s);

struct AccountMenu {
    bool shown = false;   // false: the bar draws nothing (manual-only, or no accounts model in this session)
    std::string title = "Claude accounts"; // ADR-3400: "Gemini" when that is the assistant
    std::string what = "Claude account";
    std::string label;    // the active account's label, or "Claude"
    std::string state;    // "Signed in", "No account", "Not installed"...
    AccountTone tone = AccountTone::Muted;
    struct Row {
        std::string id;
        std::string label;
        std::string state;
        std::string detail; // the email, read live
        AccountTone tone = AccountTone::Muted;
        bool active = false;
    };
    std::vector<Row> rows;
    std::string note;                                   // e.g. "Claude Code is not installed."
    std::string footer = app::claude::kActiveNotUsedYet; // the assistant runs on the active account (U-20)
    // Installed by the host.
    std::function<void(const std::string& id)> choose;
    std::function<void()> manage; // Settings > Assistant
    std::function<void()> opened; // the menu opened: check the accounts again
};

// The words and rows, from the model. `manualOnly` hides the menu: no agents, no accounts in the bar.
[[nodiscard]] AccountMenu accountMenuFrom(const app::claude::ClaudeAccounts& accounts, bool manualOnly);
// The same menu for Gemini: the one Google account Antigravity CLI is signed in to.
[[nodiscard]] AccountMenu accountMenuFrom(const app::gemini::GeminiAccount& account, bool manualOnly);
[[nodiscard]] AccountTone accountTone(const app::gemini::GeminiAccount& account);

} // namespace avgen::ui::shell
