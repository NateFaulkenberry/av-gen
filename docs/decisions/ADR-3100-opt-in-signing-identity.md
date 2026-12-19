# ADR-3100: An opt-in stable signing identity for avgen (follow-up to ADR-3089)

Status: accepted

## Context

ADR-3089 found that `avgen` is ad-hoc signed by the linker, so its designated requirement is its cdhash and macOS
privacy grants (the Desktop prompt) would be asked again after every rebuild once Studio runs as a double-clicked app.
It proposed one stable certificate plus a fixed identifier, and left the choice of certificate to the owner.

## Decision

- A CMake cache variable `AVGEN_CODESIGN_IDENTITY`, empty by default (the environment variable of the same name seeds
  it at configure time). Empty adds nothing to the build: the linker's ad-hoc signature stays and `codesign` is never
  called. An optional `AVGEN_CODESIGN_KEYCHAIN` names a keychain file to look the identity up in (used to test the
  signed path with a throwaway certificate, never the owner's keychain).
- Set, a POST_BUILD step on the `avgen` target runs
  `codesign --force --sign <identity> --identifier com.avgen.avgen --options runtime --timestamp=none avgen`
  (the identifier is `AVGEN_BUNDLE_ID`, `com.avgen.avgen` unless a worktree overrides it). The designated requirement
  names the identifier and the certificate rather than the cdhash, so it survives rebuilds.
- The identity is never stored in the repository. It is a certificate name or a SHA-1 hash given on the command line.
- Hardened runtime (`--options runtime`) is kept. It was checked with a throwaway self-signed identity: the signed
  binary starts, Dawn/Metal initialises, the system libarchive loads by `dlopen`, and Claude Code is still spawned. No
  entitlement was needed. The attach helper is built only for the test binary, so it is not signed.
- `--timestamp=none` keeps the build offline; a notarisation build would need a secure timestamp and is not this change.

## Consequences

- The default build is unchanged. The first signed build may make macOS ask whether `codesign` may use the private key
  in the keychain (answer Always Allow so later builds do not ask).
- Notarisation and a real `.app` bundle remain separate work.
