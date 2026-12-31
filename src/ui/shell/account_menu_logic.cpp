#include "ui/shell/account_menu_logic.hpp"

namespace avgen::ui::shell {

using app::claude::AccountState;

AccountTone accountTone(AccountState s) {
    switch (s) {
    case AccountState::SignedIn: return AccountTone::Good;
    case AccountState::Expired: return AccountTone::Warning;
    case AccountState::Error: return AccountTone::Error;
    case AccountState::Checking:
    case AccountState::SigningIn:
    case AccountState::SigningOut:
    case AccountState::Removing: return AccountTone::Busy;
    case AccountState::Unknown:
    case AccountState::SignedOut: return AccountTone::Muted;
    }
    return AccountTone::Muted;
}

AccountMenu accountMenuFrom(const app::claude::ClaudeAccounts& accounts, bool manualOnly) {
    AccountMenu m;
    m.shown = !manualOnly;
    const app::claude::ClaudeSettings& s = accounts.settings();
    const bool installed = accounts.binary().installed();
    for (const app::claude::AccountRecord& a : s.accounts) {
        const app::claude::AccountStatus st = accounts.status(a.id);
        AccountMenu::Row row;
        row.id = a.id;
        row.label = a.label;
        row.state = installed ? app::claude::accountStateText(st.state) : "Claude Code not installed";
        row.detail = st.email;
        row.tone = installed ? accountTone(st.state) : AccountTone::Warning;
        row.active = a.id == s.activeAccount;
        m.rows.push_back(std::move(row));
    }
    m.label = "Claude";
    if (!installed) {
        m.state = "Not installed";
        m.tone = AccountTone::Warning;
        m.note = "Claude Code is not installed.";
    } else if (const app::claude::AccountRecord* active = s.find(s.activeAccount); active != nullptr) {
        const AccountState st = accounts.status(active->id).state;
        m.label = active->label;
        m.state = app::claude::accountStateText(st);
        m.tone = accountTone(st);
    } else {
        m.state = s.accounts.empty() ? "No account" : "None active";
    }
    if (accounts.binary().tooOld()) {
        m.note = "Claude Code " + accounts.binary().version + " is older than Studio needs (" +
                 app::claude::kMinimumVersion + ").";
    }
    return m;
}

AccountTone accountTone(const app::gemini::GeminiAccount& account) {
    using SignIn = app::gemini::GeminiAccount::SignIn;
    if (!account.problem().empty()) {
        return AccountTone::Warning;
    }
    return account.state() == SignIn::SignedIn   ? AccountTone::Good
           : account.state() == SignIn::Checking ? AccountTone::Busy
                                                 : AccountTone::Muted;
}

AccountMenu accountMenuFrom(const app::gemini::GeminiAccount& account, bool manualOnly) {
    AccountMenu m;
    m.shown = !manualOnly;
    m.title = "Gemini";
    m.what = "Gemini";
    m.label = "Gemini";
    m.state = account.stateText();
    m.tone = accountTone(account);
    m.note = account.problem();
    m.footer.clear();
    AccountMenu::Row row;
    row.id = "gemini";
    row.label = "Your Google account";
    row.state = m.state;
    row.tone = m.tone;
    row.active = true;
    m.rows.push_back(std::move(row));
    return m;
}

} // namespace avgen::ui::shell
