# ADR-3122: One Houdini per art delegation (the session)

Status: accepted

## Context

Phase 1 (ADR-3092) started a fresh `hython` for every `houdini.run`:

- 5 to 15 s of start-up before every call;
- no scene between calls, so the agent had to build and export a whole network in one script, or save a `.hip` and
  reload it on the next call.

The plan (127-houdini, phase 2) asked for a Houdini that keeps its scene while the art agent works.

## Decision

- **One Houdini per art delegation.** The ToolRunner passes the delegation (with its task) as the call's owner.
  - The first `houdini.run` starts a session.
  - Later calls from the same delegation are served by the same process. The scene and the script's globals last
    between calls.
- **Starting over.** A call from another delegation, for another project, or with `fresh: true` ends the old process
  and starts a new one.
  - **A reset is always a new process, never a cleared scene.** Nothing of one request (nodes, `hou.session`, loaded
    files, module state) reaches the next.
- **How a session ends:**
  - when the request closes (`ToolRunner::close` → `ArtLane::endSessions`);
  - after `HoudiniConfig::idleTimeout` (10 minutes) with no call, through a watchdog thread, which gives the licence
    seat and memory back;
  - when a call is cancelled, cut off by a show, or runs past its time;
  - when Houdini dies;
  - on `stop()` or a new configuration.
  - Each end is a `killpg` and a reap, so a `husk` the Karma ROP started goes too.
- **The protocol.**
  - The runner's `--serve` mode reads one request path per line on **descriptor 3**. Stdin is `/dev/null`, so a
    program the script starts cannot wait on, or swallow, a request. The descriptor is not inherited by the script's
    children.
  - Each result is written through a temporary file and a rename. Studio polls for it while it watches the cancel
    flag, the time limit and the process.
  - stdout and stderr go to one session log. A call's log is the part written during that call.
  - The licence probe stays a one-shot run.
- **The sandbox and environment** are phase 1's, unchanged: the process simply lives longer.
- **The result** gains `session: {started, calls}`. A refusal after a time-out, a cut-off or a crash says the scene is
  gone. The tool description, the art role and the `houdini-authoring` skill say runs share one Houdini.
- **Kept sources** (ADR-3091) stay per call. The `.py` holds that call's script, and the saved scene is the full source
  of anything built over several calls.

## Proof

- **`test_houdini_lane.cpp` `[houdini-session]`**, with the fake hython's `--serve` mode:
  - a variable set in one call is read in the next, by the same pid;
  - `fresh` and another delegation get a new pid and none of the old variables;
  - `endSession`, the idle limit, a crash mid-call and a time-out each end the process;
  - each call's log is its own.
- **The negative sandbox test** now runs in a session. A script that starts `/bin/sh` no longer waits on a request:
  that is the bug the descriptor-3 design fixed, and the test hung before it.
- **`test_art_lane.cpp`** end to end through the fake `claude`:
  - one delegation's second call sees its first call's variable;
  - a second art delegation starts clean;
  - no Houdini is left once the request ends.
- **The Studio E2E** `regress.art-houdini-chain`: the second Houdini call needs a variable from the first.
- **The hidden `[.houdini]` real case:**
  - a network made in one run is cooked in the next, faster than the first;
  - `/bin/cat` started from the script sees no request;
  - the `.hipnc` is kept;
  - a second Houdini can take a seat while the session holds one;
  - a new session starts after the old one ended.

## Consequences

- An idle session holds about one Houdini's memory and a licence seat for up to 10 minutes after the last call, and no
  longer than its request.
- An idle session is not ended by a show: it uses no CPU. A call during a show is held, as before. A call running when a
  show starts is cut off, and the scene goes with it.
