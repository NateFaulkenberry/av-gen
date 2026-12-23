#pragma once

// One function for "put a finished section detection into a sequence": the Studio sequence panel's Analyze and the
// headless audio.apply_sections tool both call it, so a person's edits survive the same way on both paths (ADR-247,
// ADR-3200). It touches no engine and no window; the caller installs the sequence and records the undo step.

#include "analysis/structure.hpp"
#include "seq/sequence.hpp"
#include "seq/song_structure.hpp"
#include "song/reanalysis.hpp"

#include <span>
#include <string>

namespace avgen::seq {

struct StructureApplied {
    song::ReanalysisReport timeline; // the film's layer (`sectionTimeline`), per field
    ReanalysisReport structure;      // the analysis layer (`structure`); empty under Replace
    std::string summary;             // the status line the panel shows
};

// Folds `fresh` into both layers of `piece` under one policy: `merge` keeps what a person set (ADR-215, ADR-247),
// otherwise the detection replaces everything. Then re-derives the section markers and, when `beatTimes` is given,
// the beat markers. Generated Director events are not part of it: they need the panel's table and tick box.
StructureApplied applyDetectedStructure(Sequence& piece, analysis::SongStructure fresh, bool merge,
                                        std::span<const double> beatTimes = {}, bool setBeats = false);

} // namespace avgen::seq
