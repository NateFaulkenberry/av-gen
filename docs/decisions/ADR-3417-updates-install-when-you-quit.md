# ADR-3417: updates install when you quit

- Code: `src/app/updates/`, `src/app/application_updates.cpp`, `cmake/Sparkle.cmake`, `tools/package_app.sh`, `tools/ci/sign-app.sh`, `tools/ci/sign-feed.sh`, `tools/ci/check-feed.sh`
- Tests: `[updates]`, E2E `dialogs.updates`, `tools/ci/test_feed.py`, `tools/ci/test_publish.py`

## Context

AV Gen is to update itself in the background. Replacing a running, signed app safely is a solved problem, and getting it wrong leaves a
person without the app. The downloads are public, so what is installed must be proved, not assumed.

## Decision

1. **Sparkle 2.11.0 does the replacing.** It is a pinned prebuilt release, at least two weeks old when taken, and only in the ready-built app.
   Its headers and the services for sandboxed apps are left out. The package check allows exactly its known links and files.
2. **Two signatures.** The update key (Ed25519) signs the feed and the archive; Apple's certificate signs the app. The feed offers one
   version, its own, and is bound to our bundle identifier. The feed is checked in CI with the public key from the repository, by
   other code than signed it.
3. **The private key is only in one step of one CI job**, and reaches Sparkle's tool through standard input. The owner makes it.
4. **An ad-hoc rehearsal may load any library, a real build never.** An ad-hoc signature has no team, and a hardened app refuses a
   library of no team. The signing script adds that permission only to the ad-hoc build, and the real one is checked not to have it.

5. **AV Gen decides when, Sparkle only how.** Sparkle's schedule, windows and settings are off. `updates.cpp` holds the rules, knows no
   Sparkle and takes the time as a number, so every rule has a test. `sparkle_installer.mm` is the one file that talks to Sparkle.
6. **Nothing waits during a show.** Sparkle's helper swaps the app as soon as AV Gen ends, and a crash is an end. So at a show's first
   frame a prepared update is cancelled, and its helper stopped if it is still there. It is prepared again five minutes after the show.
   The same holds while another copy of AV Gen runs, since its files would be swapped under it.
7. **The team is checked by us.** Sparkle checks the update key, not that Apple's certificate is ours. Before a prepared version is offered,
   it must be notarized, have our bundle identifier and the team of the running app, and be the version the feed names.
8. **No password, ever.** Sparkle asks for one when it cannot replace the app or give the new one the same owner. So AV Gen updates itself only
   when the app belongs to the person and its folder is writable. The .pkg gives the app to the administrator who installs it.
   For anyone else a notice names the installer.
9. **Restart to Update** asks the usual question about unsaved work first. The project to open again is forgotten before it is opened,
   so a project that crashes AV Gen is opened once, not for ever.

## Consequences

About 2.4 MB in the app. If the private key is lost, installed copies cannot update and everyone downloads the installer once.
