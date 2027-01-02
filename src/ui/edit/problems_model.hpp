#pragma once

// The Problems tab's merge logic, pure (ADR-2406; plan Phase E, E-10). Four things can say "something is wrong with this
// project", and the tab shows them as one list:
//
//   Validate   the findings of an on-demand `project.validate` (the document, the assets, the route audit), checked at
//              one project revision, so a result the project has since moved past is marked stale rather than dropped
//   Opened     the open warnings the project carried when it loaded (`project.get_state`'s `warnings`)
//   Patch      the findings of the last `document.patch` (applied or dry run), until the next Validate or another project
//
// A fact two of them both report is one row (same code, pointer and message), shown once with the richer source's
// pointer. Rows are ordered errors first, then warnings, then notes, each in the order the engine reported them. Each row
// carries the editor its pointer opens (`editorFor`).
//
// Validate itself is a Never-tier call (the catalogue's `liveShow`): the tab draws its button from the availability cache's gate for
// `project.validate`, which reads Busy during a show with the reason.
// The view and the "Go to" hookup come with the Edit workspace (E-2, E-3).

#include "ui/edit/pointer_editor.hpp"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace avgen::ui::edit {

enum class Severity : std::uint8_t { Error, Warning, Note }; // the engine's "info" is a note
[[nodiscard]] const char* severityName(Severity s);

enum class ProblemSource : std::uint8_t { Validate, Opened, Patch };
[[nodiscard]] const char* sourceName(ProblemSource s);

struct Problem {
    Severity severity = Severity::Error;
    std::string code;     // "asset.missing", "route.dead"; "project.warning" for an open warning without one
    std::string message;
    std::string pointer;  // JSON pointer into `document`; empty for a finding about the document as a whole
    std::string document; // "scene" or "project"
    ProblemSource source = ProblemSource::Validate;
    EditorTarget target;  // where Go to opens; `known` false when no editor owns the pointer
    bool stale = false;   // the project moved after the Validate that found it
};

// Which project revision a Validate answered for.
struct CheckedAt {
    std::uint64_t generation = 0; // the open project
    std::uint64_t project = 0;
    friend bool operator==(const CheckedAt&, const CheckedAt&) = default;
};

struct ProblemCounts {
    std::size_t errors = 0;
    std::size_t warnings = 0;
    std::size_t notes = 0;
    [[nodiscard]] std::size_t total() const { return errors + warnings + notes; }
    friend bool operator==(const ProblemCounts&, const ProblemCounts&) = default;
};

class ProblemsModel {
public:
    // The result of `project.validate` (or `document.validate`): {valid, file, findings, counts}. False when it carries
    // no `findings` array. Replaces the last Validate and the last patch's findings (the project was just checked).
    bool setValidate(const nlohmann::json& result, CheckedAt at);
    // The open warnings, as strings. Replaces them.
    void setOpened(const std::vector<std::string>& warnings);
    // The `findings` of a `document.patch` result or of its error's `details.findings`. Replaces the last patch's.
    bool setPatch(const nlohmann::json& findings);
    // Another project opened, or this one closed: nothing carried over.
    void reset();

    // Whether a Validate has been run for this project.
    [[nodiscard]] bool validated() const { return validatedAt_.has_value(); }
    // True when the project has changed since the last Validate (`now` is the current revision).
    [[nodiscard]] bool stale(CheckedAt now) const;
    [[nodiscard]] const std::optional<CheckedAt>& validatedAt() const { return validatedAt_; }

    // The merged list. `context` resolves node and light names for Go to; `now` marks Validate rows stale.
    [[nodiscard]] std::vector<Problem> problems(CheckedAt now, const PointerContext& context = {}) const;
    [[nodiscard]] ProblemCounts counts(CheckedAt now) const;

private:
    struct Raw {
        Severity severity;
        std::string code;
        std::string message;
        std::string pointer;
        std::string document;
        ProblemSource source;
    };
    std::optional<CheckedAt> validatedAt_;
    std::vector<Raw> validate_;
    std::vector<Raw> opened_;
    std::vector<Raw> patch_;
};

// One problem as the list draws it: always its own row of three lines (the kind with its Go to, the engine's sentence,
// then the code and pointer), the sentence and detail wrapped inside the panel and never run on beside another row.
struct ProblemRow {
    Severity severity = Severity::Error;
    std::string kind;    // "Missing file"
    std::string message; // the sentence, on its own line, wrapped
    std::string engine;  // the engine's own sentence, when `message` says it in plainer words; the row's tooltip
    std::string detail;  // "asset.missing /nodes/0/asset  (older check)"; empty when there is nothing to add
    bool goTo = false;   // a Go to button follows the kind
    bool stale = false;
    bool audit = false;  // drawn in the route audit's group
    std::size_t problem = 0; // index into the list it came from
};
// One row per problem, none dropped or merged: the plain list first, then the route audit's verdicts.
[[nodiscard]] std::vector<ProblemRow> problemRows(const std::vector<Problem>& list);

// What a finding's code means to a person, as the row's kind: "Missing file", "A reaction does nothing".
[[nodiscard]] std::string problemKind(const std::string& code);
// True for the route audit's verdicts (`route.dead`, `route.hazard`): the tab groups them under "Route audit".
[[nodiscard]] bool isRouteAudit(const std::string& code);

// "1 error, 2 warnings", "No problems found", or "Not checked yet" before any Validate.
[[nodiscard]] std::string countsText(const ProblemCounts& c, bool validated);

} // namespace avgen::ui::edit
