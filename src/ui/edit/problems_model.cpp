#include "ui/edit/problems_model.hpp"

#include "ui/warning_words.hpp"

#include <fmt/format.h>

#include <algorithm>

namespace avgen::ui::edit {

const char* severityName(Severity s) {
    switch (s) {
    case Severity::Error: return "error";
    case Severity::Warning: return "warning";
    case Severity::Note: return "note";
    }
    return "error";
}

const char* sourceName(ProblemSource s) {
    switch (s) {
    case ProblemSource::Validate: return "validate";
    case ProblemSource::Opened: return "opened";
    case ProblemSource::Patch: return "patch";
    }
    return "validate";
}

namespace {

Severity severityOf(const std::string& s) {
    if (s == "error") {
        return Severity::Error;
    }
    if (s == "warning") {
        return Severity::Warning;
    }
    return Severity::Note;
}

template <typename Raw>
bool parseFindings(const nlohmann::json& findings, ProblemSource source, std::vector<Raw>& out) {
    if (!findings.is_array()) {
        return false;
    }
    out.clear();
    for (const nlohmann::json& f : findings) {
        if (!f.is_object()) {
            continue;
        }
        out.push_back(Raw{severityOf(f.value("severity", std::string("error"))), f.value("code", std::string{}),
                          f.value("message", std::string{}), f.value("pointer", std::string{}),
                          f.value("document", std::string("project")), source});
    }
    return true;
}

} // namespace

bool ProblemsModel::setValidate(const nlohmann::json& result, CheckedAt at) {
    const auto it = result.find("findings");
    if (!result.is_object() || it == result.end()) {
        return false;
    }
    if (!parseFindings(*it, ProblemSource::Validate, validate_)) {
        return false;
    }
    validatedAt_ = at;
    patch_.clear(); // the project was just checked as a whole
    return true;
}

void ProblemsModel::setOpened(const std::vector<std::string>& warnings) {
    opened_.clear();
    for (const std::string& w : warnings) {
        const bool relinked = w.rfind("relinked ", 0) == 0;
        opened_.push_back(Raw{Severity::Warning, relinked ? "asset.relinked" : "project.warning", w, {}, "project",
                              ProblemSource::Opened});
    }
}

bool ProblemsModel::setPatch(const nlohmann::json& findings) {
    return parseFindings(findings, ProblemSource::Patch, patch_);
}

void ProblemsModel::reset() {
    validatedAt_.reset();
    validate_.clear();
    opened_.clear();
    patch_.clear();
}

bool ProblemsModel::stale(CheckedAt now) const { return validatedAt_ && !(*validatedAt_ == now); }

std::vector<Problem> ProblemsModel::problems(CheckedAt now, const PointerContext& context) const {
    std::vector<Problem> out;
    const bool isStale = stale(now);
    const auto add = [&](const Raw& r) {
        // One row per fact: the same code, pointer and message from another source is the same problem.
        for (const Problem& p : out) {
            if (p.code == r.code && p.pointer == r.pointer && p.document == r.document && p.message == r.message) {
                return;
            }
        }
        Problem p;
        p.severity = r.severity;
        p.code = r.code;
        p.message = r.message;
        p.pointer = r.pointer;
        p.document = r.document;
        p.source = r.source;
        p.target = editorFor(r.document, r.pointer, context);
        p.stale = r.source == ProblemSource::Validate && isStale;
        out.push_back(std::move(p));
    };
    // Validate first: it has the pointers, so it wins a duplicate of an open warning.
    for (const Raw& r : validate_) {
        add(r);
    }
    for (const Raw& r : patch_) {
        add(r);
    }
    for (const Raw& r : opened_) {
        add(r);
    }
    std::stable_sort(out.begin(), out.end(), [](const Problem& a, const Problem& b) { return a.severity < b.severity; });
    return out;
}

ProblemCounts ProblemsModel::counts(CheckedAt now) const {
    ProblemCounts c;
    for (const Problem& p : problems(now)) {
        switch (p.severity) {
        case Severity::Error: ++c.errors; break;
        case Severity::Warning: ++c.warnings; break;
        case Severity::Note: ++c.notes; break;
        }
    }
    return c;
}

std::vector<ProblemRow> problemRows(const std::vector<Problem>& list) {
    std::vector<ProblemRow> rows;
    for (const bool audit : {false, true}) {
        for (std::size_t i = 0; i < list.size(); ++i) {
            const Problem& p = list[i];
            if (isRouteAudit(p.code) != audit) {
                continue;
            }
            ProblemRow r;
            r.severity = p.severity;
            r.kind = problemKind(p.code);
            r.message = p.message;
            if (auto said = warningWords(p.message)) {
                r.kind = std::move(said->title);
                r.message = std::move(said->under);
                r.engine = p.message;
            }
            for (char& c : r.message) {
                if (c == '\n' || c == '\r') {
                    c = ' '; // a sentence is one paragraph; the panel wraps it
                }
            }
            if (!p.pointer.empty() || p.stale) {
                r.detail = fmt::format("{} {}{}", p.code, p.pointer, p.stale ? "  (older check)" : "");
            }
            r.goTo = p.target.known;
            r.stale = p.stale;
            r.audit = audit;
            r.problem = i;
            rows.push_back(std::move(r));
        }
    }
    return rows;
}

bool isRouteAudit(const std::string& code) { return code == "route.dead" || code == "route.hazard"; }

std::string problemKind(const std::string& code) {
    struct Kind {
        const char* code;
        const char* label;
    };
    static constexpr Kind kKinds[] = {
        {"route.dead", "A reaction does nothing"},          {"route.hazard", "A reaction may not work"},
        {"asset.missing", "Missing file"},     {"asset.relinked", "File moved"},
        {"parameter.unknown", "Unknown setting"}, {"scene.unknownKey", "Unknown scene entry"},
        {"project.warning", "Project warning"}, {"project.unknownKey", "Unknown project entry"},
        {"scene.parse", "Scene cannot be read"}, {"scene.missing", "Scene missing"},
        {"project.parse", "Project cannot be read"},
    };
    for (const Kind& k : kKinds) {
        if (code == k.code) {
            return k.label;
        }
    }
    if (code.rfind("schema.", 0) == 0) {
        return "Wrong value";
    }
    if (code.rfind("trace.", 0) == 0) {
        return "Path tracing note";
    }
    return "Problem";
}

std::string countsText(const ProblemCounts& c, bool validated) {
    if (c.total() == 0) {
        return validated ? "No problems found" : "Not checked yet";
    }
    std::string s;
    const auto part = [&](std::size_t n, const char* one, const char* many) {
        if (n == 0) {
            return;
        }
        s += (s.empty() ? "" : ", ") + fmt::format("{} {}", n, n == 1 ? one : many);
    };
    part(c.errors, "error", "errors");
    part(c.warnings, "warning", "warnings");
    part(c.notes, "note", "notes");
    return s;
}

} // namespace avgen::ui::edit
