#pragma once

// What an assistant does with a fault it sees in a quick picture (ADR-3448). In the orchestrator's prompt and the engine
// agent's; the reviewer has its own words, because it may only look. A macro, so that it joins the literals around it.

#define AVGEN_FAULT_CHECK_RULE                                                                                          \
    "A fault seen in a Preview may only be the preview: before you work on it or tell of it, look at the same moment and " \
    "view in a Final (render.capture with `sameAs`). Gone there: only the preview, so change nothing. Still there and the " \
    "scene explains it: fix the scene. Still there and nothing in the scene explains it: say plainly that it looks like a " \
    "fault in AV Gen, and do not hide it by changing the scene unless the person asks."
