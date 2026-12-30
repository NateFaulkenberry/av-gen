# ADR-3416: every version is a release of its own

- Code: `tools/ci/publish.sh`, `tools/ci/app-changed.sh`, `tools/ci/not-in-app.txt`, `install.sh` (`newest`, `newer_out`)
- Tests: `tools/ci/test_publish.py`, `tools/ci/test_app_changed.py`, `tools/ci/test_installer.py`

## Context

One rolling pre-release `preview` was replaced on each push. While it was replaced a reader could meet half of it, a bad build could
not be taken back, and its tag had to be moved. Nothing had been published yet, so this could still change freely.

## Decision

1. **One GitHub release for each version**, `v0.3.142`. It is a draft until its files are uploaded and compared by checksum. One request
   makes it public and "Latest".
2. **"Latest" is the one pointer.** Installer and app read `releases/latest/download/latest.json`, then take the archive from that
   version's own release. GitHub never marks a pre-release as Latest, so the releases are not marked so; their title says "early version".
3. **Numbers only rise**, over all releases, not only over the Latest one. `avgen update` also installs only a higher number.
   So a version that was taken back is never offered again, and nobody is moved backwards.
4. **A push that changes nothing in the app publishes nothing.** The comparison is with the highest version published. With the last push,
   skipped work would be lost; with the Latest one, the revert of a bad version would look like no change and not go out.
5. **Off until the variable `PUBLISH_UPDATES` is `true`.** Taking a version back needs the browser only, and no secret.

## Consequences

A commit is sometimes not published because GitHub refuses its tag; the later push that caused this publishes it. The newest 10 releases
keep their files. Links to `releases/download/preview` never worked and are gone.
