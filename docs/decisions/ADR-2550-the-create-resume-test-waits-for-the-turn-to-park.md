# ADR-2550: the Create resume test waits for the held turn to park before it resumes

Status: accepted

## Context

`Create end to end: a show holds the task, the end of the show does not resume it, Resume does` failed once in an unlocked CPU suite at load 83 on a 12-core machine: `scene/brightness` was 1.0 where 1.9 was expected. It passed 30 of 30 alone. Commit c3c77ed50 had already added a wait for the value after the task's state flips; that wait was not the problem and was not enough.

Reproduced under load: 1 failure in 40 runs with 24 `yes` busy loops beside the case, the same `1.0 is within 0.00001 of 1.9` at the same line. The failing run's log shows the cause: the one transaction ("denser and brighter") was committed after the first message's three turns, with no resumed turn and no second user message. This is not starvation of the resumed turn and not a lost write. The resumed turn never ran.

`ControlPlane::resumeHeld` has two cases. If the held turn has ended and parked the task (`Drive::parked`, set when the turn ends with refused writes behind a show), Resume sends the model a new message and the next scripted turn writes 1.9. If the turn is still running, Resume sends nothing: "its next write goes through", the turn finishes, and the task completes, with the write the show refused still refused. The test resumed as soon as the plane pumped the show's end. The fake child plays turn 2 (a 1500 ms delay, its write refused) and turn 3 (the text that ends the request) on its own schedule; whenever the machine was slow enough that Resume landed before turn 3 ended, the test took the second case and the first-case expectation (1.9) could never arrive. The 10 s wait added in c3c77ed50 then waited out a write that was not coming.

## Decision

The test waits for the task's `Hold` activity marked `parked` (the plane appends it when the turn ends held) before it calls `resumeCurrentTask`, and the wait for 1.9 is now `REQUIRE`d, so a miss is reported at the wait and not as a bare mismatch on the next line. The product is unchanged: Resume while the turn is running is a designed case and deserves its own test if it is to be pinned; this case is the parked one.

## Consequences

The ordering the test depends on is observed, not assumed from wall time, so it holds at any load. Under the same 24 busy loops the case passed 40 of 40 after the change (1 of 40 failed before). The README row is deliberately one line; the reproduction scripts and logs are in the 23-flake-and-flicker review folder.
