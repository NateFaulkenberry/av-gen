# ADR-3456: A rehearsal follows a control to what it moves

Status: accepted (amends ADR-3360 and ADR-3420)

## Context

A rehearsal judged a key or a knob by the routes that read its own signal. In a scene whose controls feed calculated
signals, a pad that visibly opens a figure's mouth and starts its lights was reported as "changes nothing", first in the answer. An
agent told that would have rewired a control that works. The same answer spent half its length on 64 copies of one warning about the
scene, which also pushed real findings about the playing out of the eight it names, and its `worked: true` could be read
as "it plays well".

## Decision

- **Everything a control drives is followed** (`ControlReach`): from its signal, or the parameter its mapping writes,
  through calculated signals, interpret mappings, macros, source settings, published parameters and route depths. Each signal
  is visited once, so a loop ends. A route it reaches that way is watched with its depth applied, and counts for
  that control only.
- **"Changes nothing" needs proof.** It is said of a control that drives nothing, or whose own direct routes did not
  move. A control that reaches something through other signals and showed nothing is `notJudged`: a gate may have been
  shut, or already open. So is one whose signal something else in the project reads (a state's trigger, a palette's advance).
- **No strength is claimed for an indirect reaction.** Its full value is unknown, so it is never "weak", "only hard",
  "the same as its neighbour" or a silent second key. A hidden-key picture that shows nothing of it is not judged either.
- **A sweep turns no knob**, so a value only a knob moves is no longer "never moved" by it.
- **The answer starts with the verdict.** The job tools' JSON is written in reading order: summary, verdict, what was found, and
  the job's own details last. `jobRan` replaces `worked`. In a rehearsal the findings about the playing come before every warning
  about the scene, and the summary line counts them apart.
- **Alike warnings are one line with a count.** Alike means the same text without numbers, brackets and quotes. The
  record keeps them all, and `leftOut` says so.
- **`leftOut` names each place once**, with the smallest `shown` and the largest `of`, and `missing` names the keys gone from
  an object when they are few.
- **Files and frames.** `verdict.files` lists every picture, the contact sheet first. A rehearsal's job counts the
  frames of all its pictures.

## Consequences

An agent sees fewer false faults, and some controls it must look at itself. A control whose indirect effect is always
blocked is not reported as dead: the rehearsal cannot tell it from one that had nothing to act on. Following reads the project's own
data. A consumer that builds a signal's name from parts is not seen.
