#pragma once

// Results named in Create's chat are links. Studio finds the names itself in a finished message, so old messages have
// them too: a result's file name, its project path, or a markdown link to it. The folders of a named result are not
// shown. A name that was a result and is gone is crossed out. ImGui-free: tests/unit/test_result_links_logic.cpp.

#include "ui/kit/text_flow_logic.hpp"
#include "ui/workspace/create_results_logic.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace avgen::ui::workspace {

class ResultNames {
public:
    struct Entry {
        std::string job;   // "" for one that is no longer listed
        bool gone = false;
    };
    // `groups` are the results as the panel lists them; `known` are other files that have been results of this project
    // (a note was made on it, an agent made it, it was listed earlier): gone unless a listed result answers to the name.
    // Two results of one name: one that is there, then the newest. `former` is where the project's folder was earlier
    // while it was open (it was renamed or moved): a full path from then still names the result.
    [[nodiscard]] static ResultNames build(const std::vector<ResultGroup>& groups,
                                           const std::filesystem::path& projectFolder,
                                           const std::vector<std::string>& known = {},
                                           const std::vector<std::filesystem::path>& former = {});

    [[nodiscard]] const Entry* find(std::string_view name) const; // any case
    [[nodiscard]] bool empty() const { return names_.empty(); }
    // Moves only when what a name leads to changes.
    [[nodiscard]] std::uint64_t revision() const { return revision_; }
    // The names holding a space or other punctuation, longest first: they are looked for as written.
    [[nodiscard]] const std::vector<std::string>& spaced() const { return spaced_; }

private:
    struct Candidate {
        Entry entry;
        std::chrono::system_clock::time_point made{};
    };
    void add(const std::string& name, const Candidate& c);
    void addFile(const std::filesystem::path& file, const std::filesystem::path& folder, const Candidate& c);
    // The path itself, and the path it had in each former folder.
    void addWhole(const std::filesystem::path& file, const std::filesystem::path& folder, const Candidate& c);

    std::unordered_map<std::string, Candidate> names_; // by lower-case name
    std::vector<std::string> spaced_;
    std::uint64_t revision_ = 0;
    std::vector<std::filesystem::path> former_;
};

// Markdown links whose target or label is a result become marks that survive the text's parsing (`linkResults` reads
// them). Other links, and fenced code, are left as they are.
[[nodiscard]] std::string markResultLinks(std::string_view text, const ResultNames& names);

// The blocks with each named result made a link (or crossed out) and its folders gone. `partial`: the message may
// still grow, so a name at its very end waits. False when nothing was named (the blocks are untouched).
bool linkResults(std::vector<kit::FlowBlock>& blocks, const ResultNames& names, bool partial = false);

} // namespace avgen::ui::workspace
