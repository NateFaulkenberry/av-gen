# ADR-3418: What's New writes itself, and going back

- Code: `tools/ci/whats_new.py`, `src/ui/shell/whats_new*`, `Application::noticeNewVersion`, `src/app/updates/going_back*`, `install.sh` (`previous`)
- Tests: `tools/ci/test_whats_new.py`, `[whats-new]`, `[going-back]`, E2E `dialogs.whats-new`, `tools/ci/test_installer.py`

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

5. **The app that is about to be replaced is kept** in `~/.avgen-install/previous`, as a copy that takes no room. It is the folder the
   installer already used, so there is one version before, whichever way the update came.
6. **Two starts that end within ten seconds offer it.** The question comes before settings or a project are read, since either could be the
   reason. The two apps change places in one step on the disk. `avgen previous` does the same without the app.
7. **Going back holds that version back**: only a higher one is installed by itself. `avgen update` still installs it when asked.
8. **Going back opens no project and changes none.** The project that Restart to Update would open is for the new version only.
   A project saved by a newer version is asked about before it opens, because an older version drops what it does not know when it saves.

## Consequences

A merge title is public text and is read by the people who use the app. A copy built from source has no list, and says so.
