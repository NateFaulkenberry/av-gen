# ADR-3146: The art agent's choice of application is evaluated: offered lanes in the CPU suite, the choice itself against a real model on request

Status: accepted

## Context

The art agent drives five applications (Blender, Houdini, Substance 3D Designer, Painter and Sampler) and chooses between
them from what the request is, not from a name the person gives. Three things decide whether that works: the lanes it is
offered, what the chooser skill (`art-apps`) tells it, and the model's judgement. The first two are plain facts that the
suite can check. Before this, the checks were one test of the role text for two applications, and nothing tied the chooser
table to the lane tools or the skills behind it. The third cannot be checked by a fake model, and costs account usage to
check with a real one.

## Decision

### Deterministic tests (normal CPU suite, tag `[app-choice]`)

`tests/integration/test_app_choice.cpp`:

- **Availability matrix.** All 32 on/off combinations of the five applications. The art agent is offered each of an
  application's tools, its own skill and its role text exactly when that application is on; the chooser skill comes with
  any application; the orchestrator and the engine agent are never offered an art tool; an application that is off
  refuses its tool when it is called anyway. Houdini's licence (glTF or not) changes the route the text gives.
- **Chooser against tools and skills.** Every application a chooser row sends work to has lane tools and a skill that is
  preloaded with it; every application is somebody's first choice; a tool named in a skill exists and belongs to the
  application the row names; "chain N" points at the chain that is about that; each authoring skill names its
  application's working tools.
- **Request table.** Twenty-three requests, none naming an application, with their fallback rows (an application
  switched off), the no-application row, a licence row and a fetch row.
- **Scorer and harness**, proved without a model: the fake `claude` plays scripted art agents through the real control
  plane, the real attach endpoint and the stand-in lane (a right choice, a wrong application, a call to an application
  that is off, an import alone).

### The stand-in lane

`ArtLane::useStandIn(ArtLaneStandIn)` is a test and evaluation seam: availability, the offered tools and the refusal of an
application that is off stay the lane's, and only what a call returns is the stand-in's. The app never sets it.

### Real-model evaluation (hidden `[.claude-cli][app-choice]`)

The real Claude Code with Studio's real argv, agents file and plugin, against the stand-in lane that answers plausibly
for each tool and records the calls. One session per request. Each is scored on the first application lane called and on
whether the chain is sensible: the applications the job needs were used, none that is off, no more than the job needs. A
table (request, switched off, expected, first lane, chain, result) is written to a report file after every request. The
pass mark is nine in ten, every fallback row, and no application that is off called.

It spends the signed-in account's usage and is run only on the owner's request, before a change to the chooser or to a
lane's skill is merged. It needs `AVGEN_APP_CHOICE_CONFIG_DIR` (a signed-in config folder) or it skips. Nothing in the suite
or in an agent's run starts it.

## Consequences

- A chooser row naming a tool that does not exist, a skill the agent is not given with its application, or a chain that
  is not the one the row means, now fails the CPU suite.
- A change to which application the agent prefers is not caught by the CPU suite (that is the model's judgement); the
  hidden run is where it shows.
- The chooser table is the same text whatever is installed; what the agent is told is on comes from the role text and its
  tool list. Generating the table per launch is left as a proposal.
