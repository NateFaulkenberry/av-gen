# ADR-2520: the acceptance demos are ui-script arms

Status: accepted

## Context

Two owner-facing acceptance demos have to be run against a real Claude account: the C2 multi-agent demo (the ten steps
of the C2 plan's section 8: two agents delegated at once, the art agent's headless Blender, a decision card, a show that
holds the task, the change list's agent chips and one Cmd+Z, a box note and a revision beside round 1, Details > Usage and
a reopen that reads the journal) and the J1 journey from Home to a relaunch that offers Continue. Run by hand, each takes
an hour of clicking and the result is whatever the person happened to look at. Nothing checked them end to end: the
pieces had unit and integration tests, but no test drove Studio's UI through a whole iteration with delegations, and
the gap between "each piece passes" and "the demo works" is where the 2026-11 sessions kept finding defects.

## Decision

Two new `--ui-script` arms, `c2demo` and `journey`, outside `all` (they need a Claude, real or fake, and minutes). Each is a
`DemoDriver` (src/app/demo_driver.hpp, application_demo.cpp) that runs in the frame loop as the Application's friend and
does what the person does through the workspaces' own actions and the command registry: types the request into Create's
composer and sends it, answers a decision card with its default, opens and closes an output window, presses Cmd+Z, pins a
box note on the viewer's picture and requests a revision, selects in Inspect, drags a row in Edit, starts a render, enters
and leaves Perform. After each step it checks what the engine, the control plane and the journal say happened.

The bookkeeping is `DemoRun` (src/app/demo_run.hpp): phases with generous timeouts that wait on real state (an agent's row,
a task's hold, a file on disk), never on a sleep; one line per step, `ui-script <arm>: step N <name>: PASS|FAIL|SKIP
<detail>`; a capture per step into the output folder (`--demo-out` or `AVGEN_DEMO_OUT`), plus an optional time-lapse; a
summary table, a summary file, and exit 8 on any FAIL or a step that never ran. A step that depends on what a model chose
to do (whether it asked, whether both agents ran at once, whether the art agent was in Blender when the show opened) is an
honest SKIP with the reason when it did not happen, never a pass. A required phase that times out stops the run cleanly; the
app is never left waiting. Timeouts are scaled by `AVGEN_DEMO_TIMEOUT_SCALE` (default 1 against a real account, 0.25 with
`--ai-script`).

What survives a restart is checked by a second launch (`AVGEN_DEMO_REOPEN=1`): c2demo reopens the project and reads its
iterations' delegations back from the journal with none live; journey reads Home's Continue card.

`tools/demo/run-demo.sh --fake|--real c2demo|journey|both OUTDIR` runs both launches of each arm and must be run inside a
GPU-lock hold (windowed). `--fake` gives Studio a scratch preferences folder and a scratch HOME, the fake `claude`
(`--ai-script tests/data/studio/c2-demo.ai-script.json` or `journey.ai-script.json`) and the fake blender-mcp, which now
also writes a valid GLB (`glb`) and PNG (`png`) at art-relative paths so the art lane's whole path (export, preview,
import, Results authored "Art agent") runs without Blender. `--real` uses Studio's own preferences and signed-in account.
With `AVGEN_DEMO_PROVOKE_DECISION=1` (the default for `--real`) it seeds a CC0 model under the name the request asks the
art agent to use, so its import meets a file that exists and the engine has to ask (the plan's "Art agent asks" card).

The GPU suite runs both arms against the fake (`test_demo_arms_gpu.cpp`, `[demo-driver]`): every step must PASS or SKIP.

## Consequences

The demos are one command, with a capture per step and a table at the end, and a regression in any of the pieces they
cross is caught by the GPU suite rather than by the owner. The first runs found two: an import that is an iteration's
first write ran outside its transaction, so the art agent had no chip in the change list (ADR-2521); and a new project
with music landed in Overview instead of Create (ADR-2522).

The fake run gives Studio a scratch HOME, so the journey's generated music is written to that HOME's Desktop: Studio reads
a person's files only from Desktop and Downloads. Against a real account the music is written to the output folder,
under the real Desktop.

Against a real account the steps that depend on the model's choices can SKIP; a SKIP there is a finding about the model's
behaviour, not about Studio. `audio.kick` does not exist on main: the C2 prompt's "answers the kick" is wired by a model to
whichever beat signal it finds (the fake uses `audio.beat`).
