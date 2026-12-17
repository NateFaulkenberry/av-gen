# ADR-2942: A route badge opens Advanced's Modulation panel

Status: accepted

## Context

Edit's Modulation tab duplicated Advanced's Routes tab (ADR-2433). Folding Edit away leaves one place to edit routes.

## Decision

The Modulation tab is cut. A property row's route badge, Problems' Go to for `/routes/#` and Create's Reactivity change
rows open Advanced's Modulation panel on the Routes tab at that route (`ControlPanel::showRoute`).
