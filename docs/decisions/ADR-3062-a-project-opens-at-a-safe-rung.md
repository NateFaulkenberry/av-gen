# ADR-3062: a project opens at the rung it last settled at on this machine, or at Medium, and climbs from there

Status: accepted (2026-12-18), eng/project-loading

Builds on ADR-1080..1085 (the live quality ladder), ADR-1103 (the project's minimum level), ADR-1390 (what the editor
holds about a project is reset when another opens).

## Context

The ladder started every run at Ultra (rung 0) and only stepped down after ADR-1362's miss window had filled. Neon Dreams'
first frames at Ultra cost 7-10 s each on the GPU (its cloud march at 5120x2754); the first 30 frames took 143 s, and the
ladder needed several hundred frames to reach Low. A project switch did not reset the ladder at all unless the strategy
changed, so the new project inherited the old one's rung.

## Decision

1. `InteractiveResolution::startAt(rung)` sets the rung `reset` returns to (clamped to the ladder and to the project's
   minimum level) and resets to it. `reset` no longer means Ultra.
2. `liveOpeningRung(remembered, project)` (pure): the rung the project last settled at on this machine, else Medium.
3. `Application::startLiveQualityForProject` runs when the editor is set up and on every project switch
   (`resetProjectViewState`). `rememberLiveRung` stores a rung the controller has held for 600 frames in the settings'
   `live.lastRung` (project path to level token), so the next open starts there. Not while pinned; not for an untitled
   project. It is this machine's GPU, so it is in the settings file, not the project.
4. `AVGEN_SAFE_RUNG_OFF=1` is the A/B arm: open at Ultra, as before.

## Consequences

A light project opens at Medium and climbs to Ultra within a few seconds (the ordinary raise hold); a heavy one opens
where it can run. A first open of a project shows Medium briefly.
