# ADR-2751: Clean view hides every overlay in the Inspect viewport and stops selection

Status: accepted

## Decision

One toggle (toolbar button, key H, kept in user settings as `general.viewportCleanView`) turns off name labels,
gizmo icons, selection outlines and hover highlight in the Inspect viewport. Clicks and drags do not select while
it is on; flying, mouse look and scroll zoom still work. The Edit workspace's viewport is unchanged.
