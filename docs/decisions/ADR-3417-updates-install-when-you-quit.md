# ADR-3417: updates install when you quit

- Code: `cmake/Sparkle.cmake`, `tools/package_app.sh`, `tools/ci/sign-app.sh`, `tools/ci/sign-feed.sh`, `tools/ci/check-feed.sh`
- Tests: `tools/ci/test_feed.py`, `tools/ci/test_publish.py`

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

## Consequences

About 2.4 MB in the app. If the private key is lost, installed copies cannot update and everyone downloads the installer once.
