# ADR-3193: Stopping an art run stops everything it started

Status: accepted (amends ADR-2419, ADR-3090, ADR-3092, ADR-3093, ADR-3122, ADR-3130, ADR-3131, ADR-3155)

## Context

Every lane of the art agent starts its application in a process group of its own and stops it with `killpg`. ADR-3155
recorded the gap: a process that leaves the group is not reached. A script needs one `os.setsid()` or a double fork for
that. What was left then ran on through a cancel, a time-out, the end of the run and a show, using the machine's CPU, and
could still write in `art/` and the scratch folder.

Two more ways out were found while testing this.

- **Launch Services.** The profile denies exec of anything but the application, but a script can ask Launch Services to
  open an application bundle (`LSOpenCFURLRef` through ctypes, say). Measured on macOS 27.2: a bundle written by a
  sandboxed process and opened that way started as a child of launchd **with no sandbox at all**. That is not only a
  process no kill reaches: it is code of the script's choosing outside every rule of the profile. launchd itself already
  refused `launchctl submit` and `bootstrap` from a sandboxed process.
- **A blocked stop.** The MCP client joins the threads that read its server's output. A process that had left the group
  held that output open, so `stop()` waited for as long as that process lived.

## Decision

**A run is marked, and what carries the mark is the run's** (`ai/run_processes`).

- In a sandbox the mark is one more rule of that run's profile: a mach service name, unique and random, that nobody offers
  and only this profile denies. A sandbox is inherited by every child and cannot be left, so the kernel answers for any
  process whether it is in this run's sandbox (`sandbox_check`). A script can neither shed the mark nor give it to
  anything else.
- An application with a sandbox of its own denies every service it is not given, so a second name is asked too: ours
  denies the mark and allows its neighbour. A process with no sandbox allows both.
- Painter runs with no sandbox (ADR-3130), and no agent's code runs in it. Its mark is an environment variable,
  `AVGEN_RUN`.
- For Painter and Sampler, which run as a normal launch does, only programs inside the application's own bundle are
  stopped by the mark. What they ask of Creative Cloud's services is shared with the person's other applications.

**When.** The group is killed first, as before. Then every process with the mark is killed, looking again until three looks
in a row find none, for at most 3 s: a process that forks and exits over and over is caught by looking again. This is done
at the end of every run, however it ended, and by the MCP client before it joins its readers. `cancelRunning`, which a
starting show calls on the main thread, looks for at most 100 ms per run; the run's own thread then finishes.

**Houdini's session** (ADR-3122) lives on between calls. Whatever else a call left running now ends with the call; hython
stays. This is what makes "an idle session uses no CPU" true for programs a script starts.

**The profile** also denies `lsopen`, `job-creation` and `appleevent-send`. The run starts programs by exec, under the
rules, or not at all.

## Alternatives considered

- **Deny `setsid` and `setpgid` in the profile.** `posix_spawn` does both with a flag and no such call. It would also
  break honest helpers.
- **Follow parent pids.** A double fork's child belongs to launchd.
- **Kill by program name or path.** It cannot tell a run's Blender from the person's.
- **`kill(-1)` from inside the sandbox**, relying on the signal rule. If that rule ever failed to hold, it would kill
  everything the person has open.

## Consequences

- `sandbox_check` is in libSystem but in no public header, as `sandbox-exec` is deprecated: one file knows about it. If it
  went away, runs would be stopped by group only, and the tests below would fail.
- One look costs about 3 ms with 930 processes, so a run's end takes about 10 ms more.
- A program a Houdini script leaves working in the background no longer outlives its call. It must be waited for.
- Not covered: a busy thread a script leaves inside the Houdini session itself. It ends with the session, not with the
  call or a show.
- Not covered: Studio killed outright. Nothing then stops its runs, as before.

## Proof

- `tests/integration/test_art_run_containment.cpp`, with the stand-ins under the real sandbox: `setsid`, a double fork and a
  process that keeps changing its pid, for Blender and Houdini, over a cancel, the limit, a cut from another thread, the
  session's end and the run's own end; a process outside the run and one of another run that also left its group are
  untouched; the MCP client; Launch Services refused.
- The Designer, Painter and Sampler cases are in their lanes' tests. For Painter and Sampler the same program started by
  the person beside the job lives on.
