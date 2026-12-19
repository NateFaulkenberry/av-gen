# ADR-2980: Advanced's Routes list keeps what Edit's Modulation tab did

Status: accepted

## Context

Edit's Modulation tab goes with the Edit workspace (the Edit-into-Inspect fold). Four things it did had no equivalent in Advanced > Modulation > Routes, the one list left: a filter to one parameter's routes, a copy of a route, a remove that asks twice, and one history entry for each edit. The owner wants all four kept there.

## Decision

All four live in the Routes list, with their decisions in `ui/routes_list_logic.*` (ImGui-free, unit-tested) and the drawing in `ControlPanel::drawRoutesTab`.

1. **Path filter.** `ControlPanel::filterRoutesTo(path)` shows only the routes whose target is exactly that path, under a line "Routes for <path>", a "Show all" button and "N of M routes". Studio opens the list this way when it is opened at a route: a property row's route badge, Go to, and Create's Reactivity rows all arrive through the one open-at-route hook (`ControlPanel::showRoute`), which now sets the filter from the route's target. "Show all" clears it.
2. **Copy.** A "Copy" button on each route adds a twin right after it: the same source, target, depth, op and chain, enabled as the original was. What installed the original (a graph, an entity, a macro, a Director plan) is not carried over; the twin is a route the person made.
3. **Two-click remove.** "Remove" arms the button ("Remove?"); a second click on the same route removes it. It disarms when the pointer leaves the button, after three seconds, or when the route under it is not the one it was armed on. The button's ID is fixed so the second click lands on the same widget.
4. **One entry per edit.** The list's widgets edit the engine's routes in place, so `RouteEditRecorder` keeps the routes as they were when the press began and, when the gesture ends (a drag released, a click or a choice made), pushes one `AutomationChange` (routes before and after, the timeline unchanged) onto the editor's history. A drag is one entry, not sixty. Add, Copy and Remove push an entry of their own. Cmd+Z puts the routes back through the same path every other automation edit uses.

## Consequences

The recorder watches only while a press or an active widget is in play, so an idle list costs nothing. A route changed by something else during a held press (an assistant task, an undo) would be folded into that press's entry; the one-writer guard makes this a rare case, and it is the same trade the Sequence panel's drag entries make. The route row's "x" button became "Remove", so a person (and the E2E suite) finds it by its words.

Tests: `tests/unit/test_ui_routes_list.cpp` for the logic and undo; `modulation.*` in the Studio E2E suite for each of the four, with the pointer and the keyboard.

## Amendment (2026-12-19): only the list's own gestures

The recorder opened a gesture whenever the mouse was down or any item was active anywhere in Studio. The chat's
message box stays active after Send, so an assistant request ran inside such a "gesture". The route it added, already
recorded in the request's own history entry, was pushed again when the box let go, as the person's "Edit routes" above
the request's entries. Cmd+Z then removed the route instead of taking back the request's last step.
`timeline.agent-organises-params-and-routes` caught it.

A gesture now starts only with a press over the list, and is held only by one of its own widgets. A combo's or menu's
popup opened from the list counts as its own, by its parent chain, so a choice made in it is still one entry. A press
or an active text field elsewhere opens nothing. The trade named under Consequences, a route changed by something else
during a held press on the list, remains.
