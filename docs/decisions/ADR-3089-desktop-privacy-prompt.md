# ADR-3089: Who macOS asks about the Desktop, and why the signing identity is left alone for now

Status: accepted (findings); the signing change is proposed, not made

## Context

The Desktop is one of the folders macOS guards with a privacy prompt ("would like to access files in your Desktop
folder"). ADR-3085 makes it readable by default, so someone will see that prompt. Which app it names, and whether it comes
back, depends on which process macOS holds responsible and on how that process is signed.

## Findings

- Studio's `avgen` is an unbundled Mach-O, ad-hoc signed by the linker (`Identifier=avgen`, no Team ID; the embedded
  Info.plist section gives the bundle id `com.avgen.avgen`). Its designated requirement is therefore its cdhash, which
  changes on every build.
- Studio itself only stats and resolves `~/Desktop` (to check the setting and write the rule); it never lists or opens
  anything inside, so it does not raise the prompt. The prompt comes the first time Claude Code (a child of Studio) lists
  or reads inside the Desktop.
- macOS charges a child's access to its responsible process. Started from Terminal or VS Code (how Studio runs today),
  that is the terminal app: the prompt names Terminal or Code, the person allows it once, and that grant holds across
  every Studio rebuild, because the terminal's signature does not change. If the terminal already has Desktop access,
  no prompt appears at all.
- Started as a double-clicked `.app` (launchd), Studio would be its own responsible process. With ad-hoc signing each
  rebuild is a new cdhash, so macOS would ask again after every build (or silently keep denying, if it was refused once).
- Not observed here (an agent cannot answer the dialog): what Claude Code shows after a "Don't Allow". The expectation is
  a read error ("Operation not permitted") that the assistant reports, and System Settings > Privacy & Security > Files
  and Folders is where it is turned back on.

## Decision

- No change to signing in this work. A stable identity is proposed for when Studio ships as an app: sign with one
  certificate (a self-signed code-signing certificate in the login keychain, or an Apple Development certificate) and
  `--identifier com.avgen.avgen`, so the designated requirement is "identifier com.avgen.avgen and this certificate"
  and survives rebuilds. That is the owner's decision.
- The deny list (ADR-3085) does not depend on TCC; macOS's prompt is a second fence, not the first.
