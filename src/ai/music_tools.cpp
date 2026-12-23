#include "ai/music_tools.hpp"

namespace avgen::ai {

void registerMusicTools(ToolRegistry&) {}

SectionsJobResult runSectionsJob(std::shared_ptr<const analysis::AnalysisTrack>, const Hash128&, analysis::AnalysisCache&,
                                 const std::function<bool()>&, const std::function<void(double, const std::string&)>&) {
    return {};
}

} // namespace avgen::ai
