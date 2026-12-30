#include "ui/studio/project_assets.hpp"

#include "app/project_package.hpp"

#include "ui/session/tool_ids.gen.hpp"

#include <algorithm>
#include <cctype>
#include <set>
#include <utility>

namespace avgen::ui::studio {

using nlohmann::json;
namespace fs = std::filesystem;
namespace tool = session::tool;

const char* importKindName(ImportKind kind) {
    switch (kind) {
    case ImportKind::Model: return "model";
    case ImportKind::Environment: return "environment";
    case ImportKind::Texture: return "texture";
    case ImportKind::Audio: return "audio";
    case ImportKind::Project: return "project";
    case ImportKind::Unsupported: return "unsupported";
    }
    return "unsupported";
}

ImportKind importKindOf(const fs::path& file) {
    std::string ext = file.extension().string();
    std::ranges::transform(ext, ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (ext == ".glb" || ext == ".gltf") {
        return ImportKind::Model;
    }
    if (ext == ".hdr" || ext == ".exr") {
        return ImportKind::Environment;
    }
    if (ext == ".png" || ext == ".jpg" || ext == ".jpeg") {
        return ImportKind::Texture;
    }
    if (ext == ".wav" || ext == ".aif" || ext == ".aiff" || ext == ".flac" || ext == ".mp3") {
        return ImportKind::Audio;
    }
    if (ext == ".json" || app::package::isPackage(file)) {
        return ImportKind::Project;
    }
    return ImportKind::Unsupported;
}

std::string stemKeyFor(const fs::path& file) {
    std::string key;
    bool gap = false;
    for (const unsigned char c : file.stem().string()) {
        if (std::isalnum(c) != 0) {
            if (gap && !key.empty()) {
                key += '_';
            }
            key += static_cast<char>(std::tolower(c));
            gap = false;
        } else {
            gap = true;
        }
    }
    return key.empty() ? std::string("stem") : key;
}

std::vector<std::string> stemKeysFor(const std::vector<fs::path>& files) {
    std::vector<std::string> out;
    std::set<std::string> keys;
    for (const fs::path& file : files) {
        const std::string base = stemKeyFor(file);
        std::string key = base;
        for (int i = 2; keys.contains(key); ++i) {
            key = base + "_" + std::to_string(i);
        }
        keys.insert(key);
        out.push_back(std::move(key));
    }
    return out;
}

int defaultMainTrack(const std::vector<fs::path>& files) {
    for (std::size_t i = 0; i < files.size(); ++i) {
        std::string name = files[i].stem().string();
        std::ranges::transform(name, name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        for (const char* hint : {"mix", "master", "full", "song"}) {
            if (name.find(hint) != std::string::npos) {
                return static_cast<int>(i);
            }
        }
    }
    return files.empty() ? -1 : 0;
}

namespace {

enum class Target : std::uint8_t { Asset, Music, Stem };

struct Planned {
    fs::path file;
    ImportKind kind = ImportKind::Unsupported;
    Target target = Target::Asset;
    std::string stemKey;
};

FlowFailure refusal(const fs::path& file, std::string code, std::string message, std::string recovery = {}) {
    FlowFailure f;
    f.kind = FailureKind::ImportFailed;
    f.title = "Couldn't import " + file.filename().string();
    f.error = ToolError{std::move(code), std::move(message), std::move(recovery), nullptr};
    f.path = file;
    return f;
}

class ImportFlow final : public ProjectFlow {
public:
    ImportFlow(ImportRequest request, SessionFacts session, ImportCapabilities caps)
        : request_(std::move(request)), session_(std::move(session)), caps_(caps) {}

    FlowStep start() override {
        if (!session_.projectOpen) {
            return fail(refusal({}, "FAILED_PRECONDITION", "No project is open",
                                "open or create a project, then import into it"));
        }
        if (request_.mode == ImportMode::Reference && !caps_.referenceMode) {
            return fail(refusal({}, "UNSUPPORTED",
                                "Linking a file without copying it is not available",
                                "import it as a copy: it goes into the project's own assets folder"));
        }
        for (const fs::path& file : request_.files) {
            const ImportKind kind = importKindOf(file);
            if (kind == ImportKind::Project) {
                refused_.push_back(refusal(file, "INVALID_ARGUMENTS", file.filename().string() + " is a project",
                                           "open it instead: importing adds files to this project, it never "
                                           "replaces it"));
            } else if (kind == ImportKind::Unsupported) {
                refused_.push_back(refusal(file, "INVALID_ARGUMENTS",
                                           "AV Gen does not import " +
                                               (file.extension().empty() ? std::string("files with no extension")
                                                                         : file.extension().string() + " files"),
                                           "export it as GLB, HDR or EXR, PNG or JPEG, or WAV, AIFF, FLAC or MP3"));
            } else {
                plan_.push_back(Planned{file, kind, Target::Asset, {}});
            }
        }
        const auto audio = std::ranges::find_if(plan_, [](const Planned& p) { return p.kind == ImportKind::Audio; });
        if (audio != plan_.end()) {
            if (request_.audio == AudioRole::Ask && session_.hasAudio) {
                asking_ = true;
                Ask ask;
                ask.kind = AskKind::ReplaceMusic;
                ask.title = "This project has music already";
                ask.body = "Import " + audio->file.filename().string() +
                           " as a stem (a part of the song, for analysis), or replace the music with it?";
                ask.choices = {Choice::AsStem, Choice::Replace, Choice::Cancel};
                ask.path = audio->file;
                return askStep(std::move(ask));
            }
            assignAudio(request_.audio == AudioRole::Stem ? Target::Stem : Target::Music);
        }
        return next();
    }

    FlowStep onAnswer(const Answer& a) override {
        if (!asking_) {
            return outOfTurn();
        }
        asking_ = false;
        if (a.choice == Choice::Cancel) {
            FlowStep s;
            s.kind = StepKind::Cancelled;
            return s;
        }
        assignAudio(a.choice == Choice::Replace ? Target::Music : Target::Stem);
        return next();
    }

    FlowStep onCall(const CallOutcome& o) override {
        if (index_ == 0 || index_ > plan_.size()) {
            return outOfTurn();
        }
        const Planned& p = plan_[index_ - 1];
        if (o.ok()) {
            imported_.push_back(json{{"file", p.file.string()},
                                     {"kind", importKindName(p.kind)},
                                     {"as", p.target == Target::Music ? "music"
                                            : p.target == Target::Stem ? "stem"
                                                                       : "asset"},
                                     {"result", o.result}});
        } else {
            FlowFailure f = refusal(p.file, o.error->code, o.error->message, o.error->recovery);
            f.error.details = o.error->details;
            refused_.push_back(std::move(f));
        }
        return next();
    }

private:
    // The first audio file is the music (when that was the answer); every other one is a stem.
    void assignAudio(Target first) {
        bool firstSeen = false;
        std::vector<Planned*> stems;
        std::vector<fs::path> stemFiles;
        for (Planned& p : plan_) {
            if (p.kind != ImportKind::Audio) {
                continue;
            }
            p.target = (!firstSeen && first == Target::Music) ? Target::Music : Target::Stem;
            firstSeen = true;
            if (p.target == Target::Stem) {
                stems.push_back(&p);
                stemFiles.push_back(p.file);
            }
        }
        const std::vector<std::string> keys = stemKeysFor(stemFiles);
        for (std::size_t i = 0; i < stems.size(); ++i) {
            stems[i]->stemKey = keys[i];
        }
    }

    FlowStep next() {
        if (index_ < plan_.size()) {
            const Planned& p = plan_[index_++];
            FlowStep s;
            s.kind = StepKind::Call;
            switch (p.target) {
            case Target::Music:
                s.call = ToolCall{tool::asset_import_audio, json{{"file", p.file.string()}}};
                break;
            case Target::Stem:
                s.call = ToolCall{tool::audio_import_stem, json{{"file", p.file.string()}, {"key", p.stemKey}}};
                break;
            case Target::Asset:
                s.call = ToolCall{tool::asset_import, json{{"file", p.file.string()}}};
                break;
            }
            return s;
        }
        ++index_;
        if (imported_.empty()) {
            if (refused_.empty()) {
                return fail(refusal({}, "INVALID_ARGUMENTS", "Nothing to import"));
            }
            FlowFailure first = refused_.front();
            first.title = refused_.size() == 1 ? first.title : "Nothing was imported";
            FlowStep s = fail(std::move(first));
            s.done.refused = refused_;
            return s;
        }
        FlowStep s;
        s.kind = StepKind::Done;
        s.done.imported = std::move(imported_);
        s.done.refused = std::move(refused_);
        return s;
    }

    static FlowStep fail(FlowFailure f) {
        FlowStep s;
        s.kind = StepKind::Failed;
        s.failure = std::move(f);
        return s;
    }
    static FlowStep askStep(Ask ask) {
        FlowStep s;
        s.kind = StepKind::Ask;
        s.ask = std::move(ask);
        return s;
    }
    static FlowStep outOfTurn() {
        return fail(refusal({}, "INTERNAL", "the import received an answer it did not ask for"));
    }

    ImportRequest request_;
    SessionFacts session_;
    ImportCapabilities caps_;
    std::vector<Planned> plan_;
    std::size_t index_ = 0;
    bool asking_ = false;
    std::vector<json> imported_;
    std::vector<FlowFailure> refused_;
};

} // namespace

std::unique_ptr<ProjectFlow> makeImportFlow(ImportRequest request, SessionFacts session, ImportCapabilities caps) {
    return std::make_unique<ImportFlow>(std::move(request), std::move(session), caps);
}

const char* assetScopeName(AssetScope scope) {
    switch (scope) {
    case AssetScope::Project: return "project";
    case AssetScope::ProjectUnmanaged: return "project-unmanaged";
    case AssetScope::External: return "external";
    case AssetScope::Builtin: return "builtin";
    case AssetScope::Unknown: return "unknown";
    }
    return "unknown";
}

AssetScope scopeOf(const json& record) {
    if (!record.is_object()) {
        return AssetScope::Unknown;
    }
    const auto it = record.find("scope");
    if (it == record.end() || !it->is_string()) {
        return AssetScope::Unknown;
    }
    const std::string s = it->get<std::string>();
    if (s == "project") {
        return AssetScope::Project;
    }
    if (s == "project-unmanaged") {
        return AssetScope::ProjectUnmanaged;
    }
    if (s == "external") {
        return AssetScope::External;
    }
    if (s == "builtin") {
        return AssetScope::Builtin;
    }
    return AssetScope::Unknown;
}

ExternalAssets externalAssets(const json& listing) {
    ExternalAssets out;
    const json* records = nullptr;
    if (listing.is_object()) {
        for (const char* key : {"items", "assets"}) {
            if (const auto it = listing.find(key); it != listing.end() && it->is_array()) {
                records = &*it;
                break;
            }
        }
    }
    if (records == nullptr) {
        return out;
    }
    for (const json& r : *records) {
        switch (scopeOf(r)) {
        case AssetScope::External:
            out.known = true;
            ++out.external;
            out.records.push_back(r);
            break;
        case AssetScope::ProjectUnmanaged:
            out.known = true;
            ++out.unmanaged;
            out.records.push_back(r);
            break;
        case AssetScope::Project:
            out.known = true;
            ++out.project;
            break;
        case AssetScope::Builtin:
            out.known = true;
            break;
        case AssetScope::Unknown:
            break;
        }
    }
    return out;
}

ActionGate bundleGate(const json& info) {
    const ActionGate notBuilt{false, "Bundling into the project is not available"};
    if (!info.is_object()) {
        return notBuilt;
    }
    const auto detail = info.find("toolDetail");
    if (detail == info.end() || !detail->is_array()) {
        return notBuilt;
    }
    for (const json& d : *detail) {
        if (!d.is_object() || d.value("name", std::string{}) != kLocalizeTool) {
            continue;
        }
        if (!d.value("supported", false)) {
            return notBuilt;
        }
        if (!d.value("permitted", false)) {
            const std::string why = d.value("deniedReason", std::string{});
            return ActionGate{false, why.empty() ? std::string("This session may not bundle files") : why};
        }
        if (!d.value("available", false)) {
            const std::string why = d.value("unavailableReason", std::string{});
            return ActionGate{false, why.empty() ? std::string("Bundling is not available now") : why};
        }
        return ActionGate{true, {}};
    }
    return notBuilt;
}

} // namespace avgen::ui::studio
