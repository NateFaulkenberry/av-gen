#pragma once

// Export for Sharing (ADR-3413) as the sheet does it, in this process.

#include "app/project_export.hpp"

#include <filesystem>

inline avgen::Result<avgen::app::exporting::Report> exportCopy(avgen::app::Engine& engine, const std::filesystem::path& target,
                                                               const avgen::app::exporting::Boxes& boxes = {}, bool replace = false,
                                                               const avgen::app::exporting::Hooks& hooks = {}) {
    namespace exporting = avgen::app::exporting;
    const auto scratch = exporting::Scratch::make();
    if (!scratch) {
        return std::unexpected(scratch.error());
    }
    const auto order = exporting::prepare(engine, target, boxes, replace, (*scratch)->folder());
    if (!order) {
        return std::unexpected(order.error());
    }
    return exporting::run(*order, hooks);
}
