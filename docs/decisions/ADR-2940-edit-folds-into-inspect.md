# ADR-2940: The Edit workspace folds into Inspect

Status: accepted

## Context

Edit and Inspect drew the same picture over the same scene. Inspect was read-only and sent the owner to Edit with a
button; the owner kept two places that showed the one selection and had to hold which one could change it.

## Decision

Edit's editable inspector, Lights actions (Add, Duplicate, Remove, Rename), gizmo and bottom tabs live in Inspect.
Inspect's read-only facts become one About section at the top of the inspector. The bottom tabs are Assets, Stems
(which absorbs Edit's Audio tab), Problems (with Validate), History and Timeline. Move, Rotate and Scale are buttons on
the viewport toolbar, because E is fly-up while the pointer is over the picture. Clean view, the keys line and notes work
while editing.

The Edit workspace, its Audio and Modulation tabs, the Edit button and the Modulation tab's logic are deleted, with no
alias. Render becomes workspace 4 and Advanced 5. A row's route badge opens Advanced's Modulation panel at that route.
Inspect's dock layout resets once (its dockspace id is `ws/inspect-2`). Advanced's own Edit panel (brush, paint, group)
is a different thing and stays.
