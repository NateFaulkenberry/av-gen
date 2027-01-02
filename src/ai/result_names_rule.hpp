#pragma once

// How an assistant names a picture or a video to the person: Studio shows each result's name in its chat as a link
// (ui/workspace/result_links_logic), so folders only get in the way. In the orchestrator's prompt and every role's.
// A macro, so that it joins the string literals around it.

#define AVGEN_RESULT_NAMES_RULE                                                                                         \
    "When you tell of a rendered picture or video, call it by its short file name, such as lake_dusk.png, never by a "  \
    "folder or path, and do not say where it can be found: the person sees the name as a link to it."

// The app is written in American English, so what an agent writes in it is too (owner, 1 Jan 2027).
#define AVGEN_SPELLING_RULE                                                                                             \
    "Write American English (color, center, meter) to the person and in the names and notes you give things; file "    \
    "names, keys and the person's own words stay as they are."
