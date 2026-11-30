# ADR-2298: Claude accounts are Claude Code configuration folders that Studio creates and never reads

- Status: Accepted (2026-11-29), ui/114-c0-accounts (Studio UI overhaul, slice C0.1; the Claude accounts plan,
  sections 1, 3 and 4(b), approved by the owner on 2026-11-29 with no Console API-key fallback)
- Code: `app/claude_accounts.*` (the model, ImGui-free), `ai/claude_env.*` (the scrub and the folder), `app/settings.*` (the `claude` section),
  `ui/settings_panel.*` (Settings > Claude), `ui/shell/account_menu_logic.*` and `ui/shell/shell.*` (the project
  bar's account menu), `app/application.*` (wiring, `--capture-ui-open`), `tests/support/fake-claude/claude`,
  `tests/unit/test_claude_accounts.cpp`, `tests/unit/test_claude_env.cpp`

## Context

The assistant is to run the unmodified Claude Code the person installed, signed in to their own Claude subscription,
and may need more than one account (one hits its usage limit; the next continues). Anthropic's terms forbid a third
party from collecting, storing or intermediating Claude.ai credentials: sign-in must complete through Anthropic's own
flow. The owner also asked that AV Gen never hold a token.

## Decision

1. **One `CLAUDE_CONFIG_DIR` per account**, at `<preferences>/claude/accounts/<id>/` (mode 0700). The preferences
   directory is the one `AVGEN_PREFS_DIR` overrides. Claude Code keeps each folder's sign-in where it keys it (its
   Keychain entry for that folder, or its own file inside it). Studio never reads it, the Keychain or `~/.claude`.
2. **Every child sets `CLAUDE_CONFIG_DIR` explicitly**, through `ai/claude_env` (`accountEnvironment`, one
   implementation shared with the assistant's session, U-20). An account's commands use its folder. The version check uses
   `<preferences>/claude/no-account`, which never signs in. `makeLaunch` refuses an empty or relative folder, drops any
   inherited `CLAUDE_CONFIG_DIR`, and scrubs `ANTHROPIC_API_KEY`, `ANTHROPIC_AUTH_TOKEN`, `CLAUDE_CODE_OAUTH_TOKEN`,
   `CLAUDE_CODE_OAUTH_REFRESH_TOKEN`, every other `CLAUDE_CODE_*` variable, the nested-session markers, and
   `AVGEN_ATTACH_TICKET` (the U-17 relay's ticket). The Mac's default login is never read or changed.
3. **Sign-in is Claude Code's own flow**: `claude auth login` as a child in its own process group, stdin `/dev/null`
   (Studio answers no prompt and offers no paste-the-code field). The row reads "Signing in... complete it in your
   browser" with Cancel, which ends the process group. On exit, `claude auth status --json` is read again. Sign-out
   is `claude auth logout`. **Remove** signs out first and deletes only that account's folder; `remove_all` does not
   follow the folder's `projects` link, so the shared transcript store stays. If the sign-out fails, the account is
   kept and the row says so. "Remove without signing out" (and "Remove anyway" when Claude Code is missing) is the
   person's explicit choice, and its message says the sign-in may remain where Claude Code kept it.
4. **State is read live, never stored.** `auth status` gives Signed in, Not signed in, or Sign-in expired (a
   `loginExpiresAt` in the past, as epoch seconds, epoch milliseconds or ISO-8601, whatever `loggedIn` says). It also
   gives the email and organisation, shown and never written. A child's output is parsed for that JSON and for
   `--version`. It is never logged or saved, and an error line containing a URL or anything token-shaped is not shown.
5. **The settings section** `claude` holds `executable`, `activeAccount` and `accounts: [{id, label}]`, nothing else.
   Its reader fails the whole settings file on a credential-shaped key or value, as the `ai` section does; a label that
   looks like a key is refused when typed. Ids are `acc-<hex>` and nothing else is ever made into a path.
6. **The binary** is the configured path, else the first `claude` on PATH, else `~/.local/bin/claude`. If none is
   found, Settings says "Claude Code is not installed" with a link to the official setup guide
   (code.claude.com/docs/en/setup). Studio never downloads it. A version older than 2.1.318 (the first whose
   `auth status` reports `loginExpiresAt`) is flagged.
7. **Option (b)'s layout is set now.** Each account's `projects` is a relative link to `<preferences>/claude/transcripts`.
   C0.3 resumes conversations from there by absolute path.
8. **The project bar's account menu** shows the active account's label and state (a tone dot from the theme roles),
   lists the accounts with their state and email to switch between, and links to Settings > Claude. Opening it checks
   the accounts again. It is hidden in manual-only mode. The usage meter's slot is not drawn until C0.3 has usage.
9. **The assistant does not use the active account yet.** `src/ai` and the AI section are unchanged. They go in C0.3
   with programme 113's U-20. Settings and the menu say "Used by the assistant from the next update."
10. **Tests run against a fake `claude`** (`tests/support/fake-claude/claude`, a POSIX shell script). It logs each
    run's argv, its `CLAUDE_CONFIG_DIR` and whether a credential variable reached it, keeps a per-folder login file,
    and simulates `auth status`, `auth login` (succeed, fail, or hang until cancelled), `auth logout` (succeed or fail)
    and `--version`. Its login prints a token-shaped line, so the tests can prove no output is kept. The same script
    drives the captures. `--capture-ui-open settings:<section>,account-menu,sign-in:<label>` opens those surfaces in
    a `--capture-ui` run.

## Consequences

- No credential passes through Studio's memory, files or environment.
- An account cannot be signed out by Studio once Claude Code is uninstalled. Remove anyway exists for that, and says
  what it leaves.
- The owner's real two-account run (`owner_probe.sh` O1-O6) is still pending. In particular, the Keychain item per
  folder has been verified only from the documentation.
