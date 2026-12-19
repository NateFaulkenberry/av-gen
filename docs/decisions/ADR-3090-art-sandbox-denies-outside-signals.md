# ADR-3090: The art sandbox denies signals to processes outside the run

Status: accepted

## Context

The art lane's profile (ADR-2419) starts from `(allow default)` and then closes the network, writes, home-folder reads,
exec and the never-open places. It never named `signal`, so `allow default` left it open: a script in the lane could send
any signal to any process of the same user. Measured on 2026-12-19: a null signal (`kill -0`) from inside the profile
reached a process started outside it. A Blender script could therefore kill AV Gen Studio, the person's own Blender or
Houdini, or a licence server.

`(deny signal (target others))` does not close it: the same probe still reached the outside process.

## Decision

The profile carries, after the exec rules:

```
(deny signal)
(allow signal (target same-sandbox))
```

A process inside the run may still signal the processes it started (they inherit the sandbox): blender-mcp stops the
Blender it runs, and a later app stops its own helpers. Nothing outside the run can be signalled from it.

Studio's own cancel (Stop, a show cutting a run off, the lane's timeout) is unaffected: Studio is outside the sandbox and
kills the run's process group from there.

## Proof

`Negative: an art script cannot signal a process outside its run; its own children stay killable` in
`tests/integration/test_art_lane.cpp`: the stand-in (tests/tools/fake_blender_mcp.cpp, ops `signal` and `selfsignal`)
sends a null signal to a `sleep` the test started outside the sandbox and kills a child of its own. Before this change the
first step succeeded (the test failed); after it, it is EPERM, the outside process is untouched, and the child is killed.
The show cut-off and Stop cases in the same file still pass.
