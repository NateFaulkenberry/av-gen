# ADR-3418: What's New writes itself

- Code: `tools/ci/whats_new.py`, `src/ui/shell/whats_new*`, `Application::noticeNewVersion`
- Tests: `tools/ci/test_whats_new.py`, `[whats-new]`, E2E `dialogs.whats-new`

## Context

Versions number themselves (ADR-3415) and several may come out in a day. Nobody writes release notes for each.

## Decision

1. **A merge titled `Merge: <plain sentence>` is a line of What's New.** Our merges already read that way. Titles about tests, CI,
   documents, branches, or with code names in them are left out, and an ADR number at the end is cut off.
2. **`Whats-new: <sentence>` in a commit's message replaces the title**, and `Whats-new: none` hides it.
3. **Each line has the version of the build it came with**, so someone who skipped ten builds sees where the new part begins. The
   package carries the last 30 versions in one file. The release page gets its lines from the same script.
4. **Studio shows it as plain text** (Help > What's New). No web page is opened. The first start of a higher version gives one notice
   with that button; a first start ever, going back, and a self-built copy give none.

## Consequences

A merge title is public text and is read by the people who use the app. A copy built from source has no list, and says so.
