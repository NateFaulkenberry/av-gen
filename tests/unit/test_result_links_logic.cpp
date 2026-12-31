// Results named in Create's chat are links (ui/workspace/result_links_logic): which words are names, what they lead to,
// and what is shown in their place.

#include "ui/workspace/result_links_logic.hpp"

#include <catch2/catch_test_macros.hpp>

using namespace avgen::ui;
using namespace avgen::ui::workspace;

namespace {

ResultCard card(const std::string& job, const std::string& file, int minute = 0, bool present = true) {
    ResultCard c;
    c.job = job;
    c.image = "/p/proj/" + file;
    c.present = present;
    c.madeAt = std::chrono::system_clock::time_point{} + std::chrono::minutes(minute);
    return c;
}

ResultNames index(std::vector<ResultCard> cards, const std::vector<std::string>& known = {}) {
    std::vector<ResultGroup> groups(1);
    groups[0].cards = std::move(cards);
    return ResultNames::build(groups, "/p/proj", known);
}

// The paragraph as shown: a link as {shown|job}, a gone name as ~shown~.
std::string shown(const std::string& text, const ResultNames& names, bool partial = false) {
    std::vector<kit::FlowBlock> blocks{{kit::FlowBlockKind::Paragraph, {{markResultLinks(text, names), false, false}}}};
    linkResults(blocks, names, partial);
    std::string out;
    for (const kit::FlowSpan& s : blocks[0].spans) {
        out += s.gone ? "~" + s.text + "~" : !s.link.empty() ? "{" + s.text + "|" + s.link + "}" : s.text;
    }
    return out;
}

} // namespace

TEST_CASE("Result links: a file name or project path is a link and the folders are not shown", "[result-links]") {
    const ResultNames names = index({card("m", "renders/step2/liquid_marble.png"), card("k", "renders/step2/kali.png")});
    CHECK(shown("Look at liquid_marble.png.", names) == "Look at {liquid_marble.png|m}.");
    CHECK(shown("in renders/step2/liquid_marble.png, renders/step2/kali.png", names) ==
          "in {liquid_marble.png|m}, {kali.png|k}");
    CHECK(shown("(step2/liquid_marble.png)", names) == "({liquid_marble.png|m})");
    CHECK(shown("./renders/step2/Liquid_Marble.PNG: done", names) == "{Liquid_Marble.PNG|m}: done");
    CHECK(shown("/p/proj/renders/step2/kali.png\xe2\x80\x94" "a still", names) == "{kali.png|k}\xe2\x80\x94" "a still");
    // Not a result of this project: as written, folders and all.
    CHECK(shown("renders/step3/kali.png and /other/kali.png, kali.png2, mykali.png", names) ==
          "renders/step3/kali.png and /other/kali.png, kali.png2, mykali.png");
}

TEST_CASE("Result links: two of one name, the path decides, otherwise the newest that is there", "[result-links]") {
    const ResultNames names =
        index({card("old", "renders/a/shot.png", 1), card("new", "renders/b/shot.png", 2),
               card("lost", "renders/c/shot.png", 3, false)});
    CHECK(shown("shot.png", names) == "{shot.png|new}");
    CHECK(shown("renders/a/shot.png", names) == "{shot.png|old}");
    CHECK(shown("renders/c/shot.png", names) == "~shot.png~");
}

TEST_CASE("Result links: a result that is gone is crossed out, and one never made is plain", "[result-links]") {
    const ResultNames names = index({card("a", "renders/a.png", 0, false)}, {"renders/old/swept.png"});
    CHECK(shown("a.png and renders/old/swept.png", names) == "~a.png~ and ~swept.png~");
    CHECK(shown("Next I will render b.png", names) == "Next I will render b.png");
    // Back again (undo, a restore, rendered again): a link again.
    const ResultNames back = index({card("a", "renders/a.png")}, {"renders/a.png"});
    CHECK(shown("a.png", back) == "{a.png|a}");
    CHECK(back.revision() != names.revision());
}

TEST_CASE("Result links: a markdown link to a result, and other links left alone", "[result-links]") {
    const ResultNames names = index({card("m", "renders/step2/liquid_marble.png")});
    CHECK(shown("see [the marble](renders/step2/liquid_marble.png) now", names) == "see {the marble|m} now");
    CHECK(shown("![`liquid_marble.png`](file:///p/proj/renders/step2/liquid_marble.png)", names) ==
          "{liquid_marble.png|m}");
    CHECK(shown("[renders/step2/liquid_marble.png](renders/step2/liquid_marble.png)", names) ==
          "{liquid_marble.png|m}");
    CHECK(shown("[docs](https://example.com/a)", names) == "[docs](https://example.com/a)");
    CHECK(markResultLinks("```\n[x](renders/step2/liquid_marble.png)\n```", names) ==
          "```\n[x](renders/step2/liquid_marble.png)\n```");
}

TEST_CASE("Result links: while text is still coming, a name at the very end waits", "[result-links]") {
    const ResultNames names = index({card("a", "renders/a.png")});
    CHECK(shown("made a.png", names, true) == "made a.png");
    CHECK(shown("made a.png ", names, true) == "made {a.png|a} ");
    CHECK(shown("made a.png", names) == "made {a.png|a}");
}

TEST_CASE("Result links: names with spaces and renders kept as a folder of frames", "[result-links]") {
    const ResultNames names = index({card("s", "renders/final cut.png"), card("q", "renders/intro_v2/frame_0001.png")});
    CHECK(shown("Here is renders/final cut.png.", names) == "Here is {final cut.png|s}.");
    CHECK(shown("final cut.png is ready", names) == "{final cut.png|s} is ready");
    CHECK(shown("see renders/intro_v2/ and intro_v2", names) == "see {intro_v2|q} and {intro_v2|q}");
}

TEST_CASE("Result links: code blocks are left as written", "[result-links]") {
    const ResultNames names = index({card("a", "renders/a.png")});
    std::vector<kit::FlowBlock> blocks{{kit::FlowBlockKind::Code, {{"renders/a.png", true, false}}}};
    CHECK_FALSE(linkResults(blocks, names));
    CHECK(blocks[0].spans[0].text == "renders/a.png");
}

TEST_CASE("Result links: in a package, and after the project was renamed while it was open", "[result-links][package]") {
    const auto at = [](const std::string& folder) {
        ResultCard still;
        still.job = "s";
        still.image = folder + "/renders/step 2/kali.png";
        still.present = true;
        ResultCard frames;
        frames.job = "f";
        frames.image = folder + "/renders/take_1/frame_0001.png";
        frames.present = true;
        std::vector<ResultGroup> groups(1);
        groups[0].cards = {still, frames};
        return groups;
    };
    const std::string was = "/p/My Show.avgen";
    const std::string now = "/p/Late Show.avgen";
    const std::string text = "See " + was + "/renders/step 2/kali.png, kali.png and " + was + "/renders/take_1";
    CHECK(shown(text, ResultNames::build(at(was), was)) == "See {kali.png|s}, {kali.png|s} and {take_1|f}");

    const ResultNames renamed = ResultNames::build(at(now), now, {now + "/renders/gone.png"}, {was});
    CHECK(shown(text, renamed) == "See {kali.png|s}, {kali.png|s} and {take_1|f}");
    CHECK(shown("See " + now + "/renders/step 2/kali.png", renamed) == "See {kali.png|s}");
    CHECK(shown(was + "/renders/gone.png", renamed) == "~gone.png~");
    // Another project's file of the same name is not this one's.
    CHECK(shown("/p/Other.avgen/kali.png", renamed) == "/p/Other.avgen/kali.png");
}

TEST_CASE("Result links: a result kept as a small copy stays a link to it, one with no copy is crossed out",
          "[result-links][cleanup]") {
    const auto row = [](const std::string& job, const std::string& file, const nlohmann::json& small) {
        nlohmann::json f{{"path", file}, {"frame", 0}, {"present", false}};
        if (!small.empty()) {
            f["smallCopies"] = small;
        }
        return nlohmann::json{{"job", job}, {"kind", "still"}, {"created", "2026-01-01T00:00:00Z"}, {"files", {f}}};
    };
    const std::string kept = "/p/proj/.avgen/studio/kept/";
    nlohmann::json film = row("film", "/p/proj/renders/intro.mp4", {kept + "clip-7@0.jpg"});
    film["kind"] = "sequence";
    const nlohmann::json listed{{"outputs",
                                 {row("a", "/p/proj/renders/looks/dawn.png", {kept + "pic-1.jpg"}), film,
                                  row("f", "/p/proj/renders/take_1/frame_0001.png", {kept + "pic-2.jpg"}),
                                  row("g", "/p/proj/renders/looks/moth.png", nlohmann::json::array())}}};
    const ResultNames names = index(parseOutputs(listed));
    CHECK(shown("renders/looks/dawn.png and dawn.png", names) == "{dawn.png|a} and {dawn.png|a}");
    CHECK(shown("intro.mp4", names) == "{intro.mp4|film}");
    CHECK(shown("see renders/take_1", names) == "see {take_1|f}");
    CHECK(shown("renders/looks/moth.png", names) == "~moth.png~");
}
