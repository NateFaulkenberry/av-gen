#pragma once

// Whether a render shows the scene as it is: Final, or a Preview and why (ADR-3448). One function decides, from the facts a
// render's record holds, for the job's result, `output.list`, the results panel and the tools that hand a picture to the
// person. The record keeps the facts, never the answer, so the two cannot disagree.
//
// Final: the Full view, the project's render quality, the frames before it played where the scene needed them, and at
// least half the project's render size each way.

#include <nlohmann/json.hpp>

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace avgen::api {

struct RenderVerdict {
    std::optional<bool> final;        // none: the record does not say enough (an older one)
    std::vector<std::string> reasons; // of a Preview, in a person's words: "lower quality", "mist not fully formed"
    friend bool operator==(const RenderVerdict&, const RenderVerdict&) = default;
};

// `record` is a render's manifest, or what is known of it so far: `tool`, `state`, `request`, `provenance.render`,
// `preRoll` ("skipped", or {frames, seconds}) and `missing` (what a skipped one left out). A fact that is absent is not
// guessed: it leaves the answer open unless another fact already makes it a Preview.
[[nodiscard]] RenderVerdict renderVerdict(const nlohmann::json& record);

// "Final", "Preview: lower quality, small picture", or "" when it is not known.
[[nodiscard]] std::string verdictLabel(const RenderVerdict& verdict);

// `final` (true, false or null) and `previewReasons` into a tool's answer.
void putVerdict(nlohmann::json& into, const RenderVerdict& verdict);

// The call that renders a Preview in full: {tool, arguments}; null for a Final and where no such call exists. `file` is the
// picture, the video or the folder of frames.
[[nodiscard]] nlohmann::json fullRenderCall(const nlohmann::json& record, const std::filesystem::path& file);

// "Preview: lower quality. Before you show it to the person, render it in full: render.capture {...}", "Final", or "".
[[nodiscard]] std::string verdictLine(const RenderVerdict& verdict, const nlohmann::json& fullRender);

// The record beside a rendered file (for one frame of a sequence, its folder's); null when there is none.
[[nodiscard]] nlohmann::json renderRecordOf(const std::filesystem::path& file);

} // namespace avgen::api
