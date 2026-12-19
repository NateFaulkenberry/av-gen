# ADR-3085: The assistant may read folders the person lists; some places stay closed whatever the list says

Status: accepted

## Context

The owner (2026-12-18): "The orchestrator was unable to access files in a directory on my desktop. Give it access to any
dir on my desktop", without granting each folder. Until now the roles could read the project folder only (`--add-dir
<project>`). The project's own rule, `Read(<project>/**)`, was a no-op: Claude Code 2.1.330 reads a rule path that
starts with a single `/` as relative to the settings source, so it matched nothing, and `--add-dir` did the work.

## Decision

- Settings > Claude > Readable folders: a list in `ClaudeSettings::readableFolders` (`"readableFolders"` in the
  settings file), entries `~`, `~/...` or absolute, kept as written; absent means the default `["~/Desktop"]`, an empty
  list means none. Add folder... (the OS folder picker; a folder under the home is stored as `~/...`) and Remove. The
  setting is read and validated by `ClaudeSettings::fromJson` (shape) and, at each launch, by `ai::resolveReadAccess`.
- Each usable folder is passed as `--add-dir <resolved folder>` and allowed as `Read(//<resolved folder>/**)`. `//` is
  an absolute path in a rule. A folder's rule covers everything under it, so a subfolder made later needs nothing.
- The closed places, each a `--disallowedTools` rule on every launch, readable folders or none: `~/.claude`,
  `~/Library/Keychains`, `~/.ssh`, `~/.aws`, `~/.config/gh`, `~/Library/Application Support/avgen` (preferences and
  account folders), `/Library/Keychains`, the preferences folder in use (AVGEN_PREFS_DIR) and the art lane's scratch
  folders (`<temp>/avgen-art-*`). Each is listed for the HOME the child gets and for the account's own home (getpwuid),
  as written and as resolved.
- An entry is refused when it is a broad root (`/`, the home, its parent, `/Users`, `/System`, `/Library`, `/Volumes`
  and the other system roots), lies inside a closed place, or contains one, as written or after resolving symlinks and
  `..`; when it does not exist or is not a folder; or when its path holds a character the rule language treats specially
  (`( ) , * ? [ ] { } \ !`). If a closed place's own path holds one, no folder is granted at all.
- The orchestrator's role text lists the folders. Writes stay impossible: no role has Edit, Write or Bash.

## Proved on the installed Claude Code (2.1.330)

The `[.claude-cli][file-access]` contract case runs the real Claude Code with Studio's argv against a scripted Messages
API (no account): Read, Glob and Grep reach the Desktop and a subfolder made before launch; every closed place is
refused, through a symlink in the Desktop and through `..`; a deny inside an allowed folder wins; Glob and Grep never
list a link's target. The exploratory runs that led here also showed that `Read(/abs/**)` (one slash) matches nothing,
that a bare `Glob` or `Grep` allow rule lets them search anywhere (so there is none), and that spaces inside a rule's
parentheses are fine.

## Consequences

macOS protects the Desktop (TCC). The first read of a Desktop file asks for permission on behalf of whichever app is
responsible for Studio (see ADR-3089).

## Amendment (2026-12-19): `~/Documents/AV Gen` is a default too

The owner keeps AV Gen projects in `~/Documents/AV Gen`, so the default is now `["~/Desktop", "~/Documents/AV Gen"]`
(`ai::kDefaultReadableFolders`; `ClaudeSettings` starts from it). The path has a space; that is fine in a rule (see
"Proved" above), and is passed as one `--add-dir` argument and as `Read(//<home>/Documents/AV Gen/**)`.

- A default entry whose folder does not exist on this machine is skipped quietly: `resolveReadAccess` neither grants nor
  reports it (no log line), and Settings shows no warning on its row (`ai::absentDefaultReadableFolder`). Most people
  have no such folder.
- The setting stores entries as text, with no mark for "default" versus "added by the person". The rule is therefore by
  text: an entry equal, as written, to one of the defaults and whose folder is absent is skipped quietly, whoever put it
  there. Any other missing entry is refused as before (`does not exist`, a warning row and a log line). The cost is that
  a person who typed `~/Documents/AV Gen` themselves and later deletes the folder is not told; the benefit is no extra
  state in the settings file.
- An existing saved settings file keeps its list as written (`fromJson` takes a present `readableFolders` as is), so a
  file that already holds `["~/Desktop"]` does not gain the new default. There is no migration (no compat shims): such a
  person adds the folder in Settings > Claude > Readable folders > Add folder....
