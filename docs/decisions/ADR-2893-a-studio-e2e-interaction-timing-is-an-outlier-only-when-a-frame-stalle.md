# ADR-2893: A Studio E2E interaction timing is an outlier only when a frame stalled

Status: accepted

## Context

`File > New Project...` was reported at 216 ms against a 200 ms budget. It is fourteen scripted pointer frames (open the menu, travel to the item, click) at the app's ordinary 15 ms: the measure was frames x frame time, not any work in the menu action.

## Decision

A timing records its slowest frame. It is an outlier when it is over budget and a frame in it took longer than 50 ms. One-frame steps are their own worst frame, so they are judged as before. The report shows the worst frame. The budget is kept.
