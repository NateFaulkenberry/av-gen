# ADR-2620: step 9 failed on a legitimate iteration: only the orchestrator changed things

Status: accepted

## Context

The third real-account C2 demo run failed step 9: iteration 2 ("Address the attached notes") reported "no agent chips (no agent attributed)". The journal shows the product was right. Iteration 2's outcome has `byAgent` art 0 changed targets and avgen 3, and `affected.attribution` names `avgen` on the node, the parameter `nodes/obelisk_body/emissiveBoost` and the route. Nothing is unattributed. The art agent re-exported `art/out/obelisk_body.glb` and the preview (outside the project's tracked files) and, because `asset.import` can only refuse or version, did not import; the orchestrator matched the look with a 0.35x glow instead. ADR-2450 shows chips only when an agent other than the orchestrator named a change, so with only the orchestrator's changes the chip row is empty by design.

## Decision

A driver error, not a product defect. Step 9 asked for an Art or Engine chip, which depends on the model's choices. It now asks the product's rule: the iteration changed something and none of its changes is unattributed. A new `attributionTally(groups)` (rows, unattributed rows) in `change_set_logic` states the rule, with a unit test on the real iteration's affected block; the verdict text reports "all by the Orchestrator" when no chips show.

## Consequences

The product needed no change. Step 8 (iteration 1 had Art and Orchestrator chips) is unchanged.

Import naming (secondary): the project already held a different, untracked `assets/models/obelisk_body.glb`; with the question answered Yes ("import beside the old one") the importer's `ifExists: version` saved ours as `obelisk_body-2.glb` (`<stem>-<n>.glb`). The scene object is still called `obelisk_body` and uses `-2`. That is the designed naming; the orchestrator's "didn't get the name you asked for" was accurate, since the prompt asked for the plain name.
