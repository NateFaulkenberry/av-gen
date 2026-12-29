#pragma once

// The owner's rule on sound: an agent never brings in a song, stem or sound to test with. The text of every role
// that can import carries AVGEN_SOUND_IMPORT_RULE, and the two tools that bring sound in carry
// AVGEN_SOUND_IMPORT_TOOL_RULE. Macros, so that they join the string literals around them.

#define AVGEN_SOUND_IMPORT_RULE                                                                                         \
    "Never bring a song, stem or sound into a project to test with. Import sound only when the person asked for that "   \
    "sound in this project. That holds for testing a music link, a meter or anything else, even for a moment, and for "  \
    "every source: another project, the Mac's own sounds or a tone you generate. If the project has no audio of its "   \
    "own (no song, stems or live input the person set up), set up the links as asked, say plainly that there is "        \
    "nothing to test them against, and ask for the song or offer to test once there is one. A project meant for live "   \
    "input has nothing to test against while nothing is playing in."

#define AVGEN_SOUND_IMPORT_TOOL_RULE                                                                                    \
    " Use it only when the person asked for this sound in this project, never to test a music link, a meter or "         \
    "anything else: if the project has no audio of its own, say there is nothing to test against."
