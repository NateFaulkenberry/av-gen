#include "ui/studio/export_model.hpp"

#include "app/project_package.hpp"
#include "ui/studio/project_flows.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cstdio>

namespace avgen::ui::studio {

namespace fs = std::filesystem;
namespace exporting = app::exporting;

ExportModel::~ExportModel() {
    close();
    for (const auto& reading : readings_) {
        reading->thread.join();
    }
}

void ExportModel::close() {
    for (const auto& reading : readings_) {
        reading->stop = true;
    }
}

void ExportModel::open(exporting::Used used, const fs::path& elsewhere) {
    close();
    used_ = std::move(used);
    boxes_ = {};
    asked_.clear();
    error.clear();
    const fs::path place = exporting::defaultPlace(used_.project);
    std::snprintf(name.data(), name.size(), "%s", place.empty() ? "Untitled" : app::package::shownName(place).c_str());
    location = place.empty() ? elsewhere : place.parent_path();
    wanted = true;
    focusName = true;
    before_.reset();
    read(false);
}

void ExportModel::read(bool sources) {
    close();
    std::erase_if(readings_, [](const std::shared_ptr<Reading>& r) {
        if (r->ended) {
            r->thread.join();
        }
        return r->ended.load();
    });
    auto reading = std::make_shared<Reading>();
    reading->sources = sources;
    readings_.push_back(reading);
    reading->thread = std::thread([r = reading.get(), used = used_] { // joined before it goes
        exporting::Contents found = exporting::measure(used, {r->sources, true, true}, &r->stop);
        if (!r->stop) {
            const std::lock_guard lock(r->mutex);
            r->contents = std::move(found);
        }
        r->ended = true;
    });
}

void ExportModel::setBoxes(const exporting::Boxes& boxes) {
    boxes_ = boxes;
    if (boxes_.sources && !readings_.empty() && !readings_.back()->sources) {
        before_ = contents();
        read(true);
    }
}

fs::path ExportModel::target() const {
    const std::string clean = cleanProjectName(name.data());
    if (clean.empty() || location.empty()) {
        return {};
    }
    return location / (clean + std::string(app::package::kExtension));
}

std::string ExportModel::problem() const {
    if (std::string bad = projectNameProblem(name.data()); !bad.empty()) {
        return bad;
    }
    if (location.empty()) {
        return "Choose where the copy goes";
    }
    return exporting::placeProblem(target(), used_.project);
}

bool ExportModel::asksToReplace() const {
    std::error_code ec;
    return !replacing() && fs::symlink_status(target(), ec).type() != fs::file_type::not_found;
}

std::optional<exporting::Contents> ExportModel::contents() const {
    if (!readings_.empty()) {
        Reading& last = *readings_.back();
        const std::lock_guard lock(last.mutex);
        if (last.contents) {
            return last.contents;
        }
    }
    return before_;
}

bool ExportModel::lookingForSources() const {
    if (!boxes_.sources || readings_.empty()) {
        return false;
    }
    Reading& last = *readings_.back();
    const std::lock_guard lock(last.mutex);
    return !last.contents;
}

std::string sizeWords(std::uint64_t bytes) {
    const double b = static_cast<double>(bytes);
    if (b >= 1e9) {
        return fmt::format("{:.1f} GB", b / 1e9);
    }
    if (b >= 1e6) {
        return fmt::format("{:.0f} MB", b / 1e6);
    }
    return fmt::format("{:.0f} KB", bytes == 0 ? 0.0 : std::max(1.0, b / 1e3));
}

std::string exportStatus(const exporting::State& state) {
    if (!state.running) {
        return {};
    }
    const std::string name = app::package::shownName(state.target);
    return state.stopping ? fmt::format("Stopping the export of {}", name)
                          : fmt::format("Exporting {} {:.0f}%", name, state.progress * 100.0);
}

ExportEnd exportEnd(const exporting::State& state) {
    if (state.running) {
        return {};
    }
    const std::string name = app::package::shownName(state.target);
    if (state.report) {
        return {true, fmt::format("Exported {}", name),
                fmt::format("{} in {}", sizeWords(state.report->bytes), state.report->item.parent_path().filename().string())};
    }
    if (!state.error.empty()) {
        return {false, fmt::format("{} was not exported", name), state.error};
    }
    return {};
}

} // namespace avgen::ui::studio
