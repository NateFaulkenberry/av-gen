// ADR-3414: a project's folder that was renamed, moved or deleted, and the writers that must not make it again.

#include "ai/run_files.hpp"
#include "app/autosave.hpp"
#include "app/workspace_journal.hpp"
#include "core/project_folder.hpp"
#include "take/take_writer.hpp"
#include "ui/workspace/create_logic.hpp"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <fstream>
#include <unistd.h>

using namespace avgen;
namespace fs = std::filesystem;

namespace {
struct Folder {
    fs::path root = fs::temp_directory_path() / ("avgen_project_folder_" + std::to_string(::getpid()));
    Folder() {
        fs::remove_all(root);
        fs::create_directories(root);
        root = fs::canonical(root);
    }
    ~Folder() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
};
} // namespace

TEST_CASE("an open folder is found again after a rename and a move", "[project-folder]") {
    Folder f;
    const fs::path a = f.root / "a.avgen";
    fs::create_directories(a);
    FolderWatch watch;
    CHECK(watch.where().empty());
    watch.follow(a);
    CHECK(watch.where() == a);
    CHECK_FALSE(projectFolderGone(a));
    fs::create_directories(f.root / "in");
    fs::rename(a, f.root / "in" / "b.avgen");
    CHECK(projectFolderGone(a));
    CHECK(watch.where() == f.root / "in" / "b.avgen");
    fs::remove_all(f.root / "in");
    CHECK(watch.where().empty());
    CHECK_FALSE(projectFolderGone({}));
    CHECK(inTrash("/somewhere/.Trash/b.avgen"));
    CHECK_FALSE(inTrash("/somewhere/b.avgen"));
}

TEST_CASE("nothing that writes into a project makes its folder again", "[project-folder]") {
    Folder f;
    const fs::path gone = f.root / "gone.avgen";
    const fs::path picture = f.root / "picture.png";
    std::ofstream(picture) << "x";

    CHECK_FALSE(app::autosave::keepVersion(gone, app::autosave::Kind::Saved, {}).has_value());
    CHECK_FALSE(app::appendJournalRecord(app::journalPath(gone), nlohmann::json{{"a", 1}}).has_value());
    CHECK_FALSE(ai::clearArtTarget(gone, gone / "art" / "x.png").has_value());
    take::TakeWriterOptions take;
    take.takesDir = gone / "takes";
    take.name = "one";
    CHECK_FALSE(take::TakeWriter::create(std::move(take)).has_value());
    std::string error;
    CHECK(ui::workspace::copyReference(picture, gone, error).empty());
    CHECK(error.find("Save As") != std::string::npos);
    CHECK_FALSE(fs::exists(gone));
}
