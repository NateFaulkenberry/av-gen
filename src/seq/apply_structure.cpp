#include "seq/apply_structure.hpp"

#include "seq/song_structure.hpp"
#include "song/from_analysis.hpp"

#include <fmt/format.h>

namespace avgen::seq {

StructureApplied applyDetectedStructure(Sequence& piece, analysis::SongStructure fresh, bool merge,
                                        std::span<const double> beatTimes, bool setBeats) {
    StructureApplied out;
    // Two layers, updated from the same detection under two policies (ADR-247). `structure` is the analyzer's report
    // and follows ADR-215's per-section rule; `sectionTimeline` is the film and follows ADR-247's per-field one, so a
    // passage somebody retyped keeps its type and still gets the better boundaries.
    const song::ReanalysisPolicy policy = merge ? song::ReanalysisPolicy::Merge : song::ReanalysisPolicy::Replace;
    out.timeline = song::applyAnalysis(piece.sectionTimeline, fresh, piece.shotLanguage, policy);
    if (merge) {
        out.structure = reanalyze(piece.structure, fresh);
        out.summary = out.structure.summary();
    } else {
        piece.structure = std::move(fresh);
        out.summary = fmt::format("{} section(s) found", piece.structure.sections.size());
    }
    piece.refreshSectionMarkers();
    if (setBeats) {
        piece.setBeatMarkers(beatTimes);
    }
    return out;
}

} // namespace avgen::seq
