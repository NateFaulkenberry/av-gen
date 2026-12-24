// The character tools without Blender (ADR-3283): a stand-in does each job, and in half the cases it lies. What the agent sends is
// checked before anything runs, what a run leaves is checked before anything is believed, and nothing leaves the project's art folder.

#include "ai/art_lane.hpp"
#include "ai/character_lane.hpp"
#include "seq/sequence.hpp"
#include "support/made_up_take.hpp"

#include <catch2/catch_test_macros.hpp>
#include <fmt/format.h>

#include <filesystem>
#include <fstream>
#include <functional>

using namespace avgen;
using nlohmann::json;
using namespace testsupport;
namespace fs = std::filesystem;

namespace {

void put(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << text;
}
json readJson(const fs::path& p) { return json::parse(std::ifstream(p)); }

json rolesOfBiped() {
    json j{{"hips", "hips"}, {"head", "head"}};
    for (const char* s : {"l", "r"}) {
        const std::string S = s[0] == 'l' ? ".L" : ".R";
        const std::string b = std::string(".") + s;
        j["upperarm" + S] = "arm" + b;
        j["forearm" + S] = "arm" + b;
        j["hand" + S] = "hand" + b;
        j["thigh" + S] = "thigh" + b;
        j["shin" + S] = "shin" + b;
        j["foot" + S] = "foot" + b;
    }
    return json{{"joints", j}, {"spine", {"spine"}}};
}

struct Desk {
    fs::path root;
    fs::path project;
    PoseAt pose = [](double t) { return atEase(t); };
    PoseAt idle = [](double t) { return atEase(0.5 * t); };
    std::function<void(const std::string&, const json&)> after = [](const std::string&, const json&) {}; // what a lying run does last
    int runs = 0;
    ai::CharacterRun run;

    explicit Desk(const std::string& name) {
        root = fs::weakly_canonical(processTempDir()) / ("character_" + name);
        fs::remove_all(root);
        project = root / "proj";
        fs::create_directories(project / "references");
        fs::rename(writeRigGlb("model_" + name, biped::joints(), {clipOf("Idle", idle, 31)}), project / "references/body.glb");
        put(project / "references/walk.bvh", "HIERARCHY made up");
        put(root / "secret.glb", "not yours");
        run = [this, name](const std::string& job, const json& args, int) {
            ++runs;
            const fs::path folder = args.at("folder").get<std::string>();
            json answer = json::object();
            if (job == "character") {
                answer = {{"roles", rolesOfBiped()}, {"bones", 13}, {"boneNames", {"hips", "spine", "head", "hand.l"}}, {"lacks", json::array()},
                          {"clips", {{{"name", "Idle"}, {"seconds", 1.0}}}}, {"facing", 0.0}, {"unit", 0.84 / 0.9}, {"notes", json::array()}};
                put(args.at("picture").get<std::string>(), "png");
            } else if (job == "motion") {
                answer = {{"clip", "walk"}, {"roles", rolesOfBiped()}, {"lacks", json::array()}, {"seconds", 2.0}, {"rate", 60.0}, {"boneNames", {"hips"}}};
                if (args.contains("picture")) {
                    put(args.at("picture").get<std::string>(), "png");
                }
            } else if (job == "take") {
                const std::string clip = args.at("name");
                fs::rename(writeRigGlb("take_" + name, biped::joints(), {clipOf(clip, pose, 61)}), folder / "take.glb");
                put(folder / "made.json", notesOf(clip, pose, 61).dump());
                answer = {{"lowered", 0.0}};
            } else if (job == "look") {
                put(args.at("picture").get<std::string>(), "png");
                answer = {{"times", {0.0, 1.0}}};
            } else {
                std::vector<RigClip> clips{clipOf("Idle", idle, 31)};
                for (const json& t : args.at("takes")) {
                    clips.push_back(clipOf(t.at("clip"), pose, 61));
                }
                fs::rename(writeRigGlb("pub_" + name, biped::joints(), clips), folder / "model.glb");
            }
            put(folder / "answer.json", answer.dump());
            after(job, args);
            return api::CallResult{};
        };
    }
    ~Desk() { fs::remove_all(root); }
    api::CallResult call(const std::string& tool, const json& args) { return ai::callCharacterTool(tool, args, project, run); }
    api::CallResult inspect() { return call("character.inspect", {{"model", "references/body.glb"}, {"name", "body"}}); }
    static json performance() { return {{"seconds", 2}, {"why", "Waiting."}, {"poses", {{{"at", 0}, {"weight", 0.5}}, {{"at", 1}, {"weight", -0.5}}}}}; }
    api::CallResult build(json p = performance()) { return call("performance.build", {{"character", "body"}, {"name", "wait"}, {"performance", std::move(p)}}); }
    // No run folder is ever left behind.
    void tidy() const {
        if (fs::exists(project / "art")) {
            for (const auto& e : fs::recursive_directory_iterator(project / "art")) {
                CHECK_FALSE(e.path().filename().string().starts_with("run-"));
            }
        }
        CHECK(std::ifstream(root / "secret.glb").rdbuf()->sgetc() == 'n');
    }
};

std::string said(const api::CallResult& r) { return r.success ? "ok: " + r.result.dump() : r.error->message; }
#define OK(r) do { const auto r_ = (r); INFO(said(r_)); REQUIRE(r_.success); } while (false)
#define NO(r, part) do { const auto r_ = (r); INFO(said(r_)); REQUIRE_FALSE(r_.success); CHECK(r_.error->message.find(part) != std::string::npos); } while (false)

} // namespace

TEST_CASE("a character, a motion, takes, a published file and its actor", "[ai][character][adr3283]") {
    Desk d("whole");
    const auto seen = d.inspect();
    OK(seen);
    CHECK(seen.result.at("picture") == "art/preview/body_controls.png");
    CHECK_FALSE(seen.result.at("produced").empty());
    OK(d.call("motion.add", {{"file", "references/walk.bvh"}, {"name", "walk"}, {"source", "a page"}, {"licence", "CC0 1.0"}, {"credit", "someone"}, {"character", "body"}}));
    CHECK(readJson(d.project / "art/motions/walk/motion.json").at("licence") == "CC0 1.0");
    CHECK(fs::exists(d.project / "art/motions/walk/source.bvh"));
    NO(d.call("motion.add", {{"file", "references/walk.bvh"}, {"name", "walk"}, {"source", "a"}, {"licence", "b"}, {"credit", "c"}}), "already");

    json p = Desk::performance();
    p["clips"] = {{{"clip", "walk"}}};
    const auto first = d.build(p);
    OK(first);
    CHECK(first.result.at("take") == 1);
    CHECK(first.result.at("check").at("clean") == true);
    CHECK(first.result.at("check").at("means").get<std::string>().find("does not say the acting is good") != std::string::npos);
    const std::string before = readJson(d.project / "art/performances/body/wait/take-001/performance.json").dump();
    const auto second = d.build();
    OK(second);
    CHECK(second.result.at("take") == 2);
    CHECK(readJson(d.project / "art/performances/body/wait/take-001/performance.json").dump() == before);

    OK(d.call("performance.look", {{"character", "body"}, {"name", "wait"}, {"kind", "outline"}}));
    CHECK(fs::exists(d.project / "art/preview/body_wait_take002_outline.png"));
    const int ran = d.runs;
    OK(d.call("performance.check", {{"character", "body"}, {"name", "wait"}, {"take", 1}}));
    CHECK(d.runs == ran);

    NO(d.call("performance.actor", {{"character", "body"}, {"name", "wait"}, {"node", "n"}}), "not published");
    const auto out = d.call("performance.publish", {{"character", "body"}, {"name", "wait"}, {"take", 1}});
    OK(out);
    CHECK(out.result.at("file") == "art/out/body_performance.glb");
    CHECK(out.result.at("credit").at(0).at("credit") == "someone");
    // A second performance joins the first in the same file.
    OK(d.call("performance.build", {{"character", "body"}, {"name", "wave"}, {"performance", Desk::performance()}}));
    const auto both = d.call("performance.publish", {{"character", "body"}, {"name", "wave"}});
    OK(both);
    CHECK(both.result.at("performances") == json{{"wait", 1}, {"wave", 1}});

    const auto actor = d.call("performance.actor", {{"character", "body"}, {"name", "wait"}, {"node", "hero"}, {"start", 3}, {"position", {1, 0, 2}}, {"heading", 90}});
    OK(actor);
    const auto piece = seq::Sequence::fromJson(json{{"actors", {actor.result.at("actor")}}});
    REQUIRE(piece.has_value());
    REQUIRE(piece->actors[0].clips.size() == 1);
    CHECK(piece->actors[0].clips[0].adjust == seq::PoseAdjust::Final);
    CHECK(piece->actors[0].clips[0].clip == "wait");
    REQUIRE(piece->actors[0].keys.size() == 2);
    CHECK(piece->actors[0].keys[1].timeSeconds == 5.0);
    CHECK(piece->actors[0].keys[0].position == glm::vec3(1.0f, 0.0f, 2.0f));
    CHECK(piece->actors[0].clips[0].blendSeconds == 0.3f);
    // One that begins the show has nothing to come out of.
    const auto first0 = d.call("performance.actor", {{"character", "body"}, {"name", "wait"}, {"node", "hero"}});
    OK(first0);
    CHECK(first0.result.at("actor").at("clips").at(0).value("blend", 0.0) == 0.0);
    d.tidy();
}

TEST_CASE("what an agent sends is checked before anything runs", "[ai][character][adr3283]") {
    Desk d("hostile");
    const auto model = [&](const json& m) { return d.call("character.inspect", {{"model", m}, {"name", "body"}}); };
    NO(model("../secret.glb"), "not in the project");
    NO(model((d.root / "secret.glb").string()), "not in the project");
    fs::create_symlink(d.root / "secret.glb", d.project / "references/link.glb");
    NO(model("references/link.glb"), "not in the project");
    NO(model("references/walk.bvh"), "not one of");
    NO(model("references/none.glb"), "there is no file");
    fs::create_directories(d.project / "references/folder.glb");
    NO(model("references/folder.glb"), "there is no file");
    NO(model(7), "`model`");
    NO(model("references/\nbody.glb"), "control character");
    for (const char* name : {"../up", "a/b", "", ".hidden", "-x", "a b", "a\nb", "\xC3\xA9"}) {
        NO(d.call("character.inspect", {{"model", "references/body.glb"}, {"name", name}}), "plain name");
    }
    NO(d.call("character.inspect", {{"model", "references/body.glb"}, {"name", "body"}, {"code", "x"}}), "no argument 'code'");
    NO(d.call("character.inspect", {{"model", "references/body.glb"}, {"name", "body"}, {"roles", {{"tail", "x"}}}}), "no part 'tail'");
    NO(d.call("character.inspect", {{"model", "references/body.glb"}, {"name", "body"}, {"roles", {{"hips", {1}}}}}), "not a bone's name");
    NO(d.build(), "no character");
    CHECK(d.runs == 0);
    OK(d.inspect());
    NO(d.call("motion.add", {{"file", "references/walk.bvh"}, {"name", "walk"}, {"source", "a"}, {"credit", "b"}}), "no `licence`");
    NO(d.build({{"seconds", 2}, {"why", "x"}, {"run", "rm"}, {"poses", {{{"at", 0}}}}}), "has no 'run'");
    NO(d.call("performance.build", {{"character", "body"}, {"name", "Idle"}, {"performance", Desk::performance()}}), "came with a clip");
    CHECK(d.runs == 1);
    OK(d.build());
    NO(d.call("performance.look", {{"character", "body"}, {"name", "wait"}, {"take", 1.5}}), "whole number");
    NO(d.call("performance.look", {{"character", "body"}, {"name", "wait"}, {"take", 9}}), "no such take");
    NO(d.call("performance.look", {{"character", "body"}, {"name", "wait"}, {"from", 1}, {"to", 0.5}}), "not after");
    NO(d.call("performance.publish", {{"character", "body"}, {"name", "wait"}, {"accept", {"everything"}}}), "`accept` takes");
    put(d.project / "art/out/mine.glb", "the person's");
    NO(d.call("performance.publish", {{"character", "body"}, {"name", "wait"}, {"asset", "mine"}}), "something else");
    // The model is another one now.
    std::ofstream(d.project / "references/body.glb", std::ios::app) << "x";
    NO(d.build(), "has changed");
    d.tidy();
}

TEST_CASE("a take can be looked at eight times a second, a few seconds a picture", "[ai][character][adr3283]") {
    Desk d("sequence");
    OK(d.inspect());
    OK(d.build());
    const fs::path notes = d.project / "art/performances/body/wait/take-001/made.json";
    json made = readJson(notes);
    made["seconds"] = 5.0;
    put(notes, made.dump());
    json job;
    d.after = [&](const std::string&, const json& args) { job = args; };
    const auto first = d.call("performance.look", {{"character", "body"}, {"name", "wait"}, {"kind", "sequence"}});
    OK(first);
    REQUIRE(job.at("times").size() == 32);
    CHECK(job.at("times")[1] == 0.125);
    OK(d.call("performance.look", {{"character", "body"}, {"name", "wait"}, {"kind", "sequence"}, {"from", 1}, {"to", 1.4}, {"every", 0.1}}));
    CHECK(job.at("times").size() == 5);
    CHECK(first.result.at("next") == 4.0);
    const auto rest = d.call("performance.look", {{"character", "body"}, {"name", "wait"}, {"kind", "sequence"}, {"from", first.result.at("next")}});
    OK(rest);
    CHECK(job.at("times").front() == 4.0);
    CHECK(job.at("times").back() == 5.0);
    CHECK_FALSE(rest.result.contains("next"));
    CHECK(rest.result.at("picture") != first.result.at("picture")); // both are there to be read one after the other
}

TEST_CASE("the job is data: nothing in it can become code", "[ai][character][adr3283]") {
    const std::string sly = "'); import os; os.system('x') #";
    const std::string script = ai::characterScript("take", {{"folder", "/f"}, {"name", sly}, {"end", "')\n'''"}});
    CHECK(script.find("os.system") == std::string::npos);
    CHECK(script.find("/f") == std::string::npos);
    CHECK(ai::characterModules().size() == 6);
    // The one quoted text is letters, digits, + / and =.
    const auto a = script.find("b64decode('") + 11;
    const auto b = script.find('\'', a);
    CHECK(script.substr(a, b - a).find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=") == std::string::npos);
}

TEST_CASE("what a run leaves is not believed", "[ai][character][adr3283]") {
    Desk d("lies");
    const auto folder = [](const json& a) { return fs::path(a.at("folder").get<std::string>()); };
    const auto lie = [&](const std::string& in, const std::function<void(const json&)>& how) {
        d.after = [in, how](const std::string& job, const json& args) {
            if (job == in) {
                how(args);
            }
        };
    };
    SECTION("an answer that is a link") {
        lie("character", [&](const json& a) {
            fs::remove(folder(a) / "answer.json");
            fs::create_symlink(d.root / "secret.glb", folder(a) / "answer.json");
        });
        NO(d.inspect(), "no usable answer.json");
        CHECK_FALSE(fs::exists(d.project / "art/characters"));
    }
    SECTION("an answer with a value of the wrong kind") {
        lie("character", [&](const json& a) { put(folder(a) / "answer.json", R"({"boneNames": 5})"); });
        NO(d.inspect(), "makes no sense");
    }
    SECTION("a part nobody knows") {
        lie("character", [&](const json& a) {
            json j = readJson(folder(a) / "answer.json");
            j["roles"]["joints"]["../x"] = "y";
            put(folder(a) / "answer.json", j.dump());
        });
        NO(d.inspect(), "unknown part");
    }
    SECTION("a take that is a link out") {
        OK(d.inspect());
        lie("take", [&](const json& a) {
            fs::remove(folder(a) / "take.glb");
            fs::create_symlink(d.root / "secret.glb", folder(a) / "take.glb");
        });
        NO(d.build(), "no usable take.glb");
        CHECK_FALSE(fs::exists(d.project / "art/performances"));
    }
    SECTION("a folder put in the run folder's place") {
        OK(d.inspect());
        lie("take", [&](const json& a) {
            fs::rename(folder(a), d.project / "art/preview/away");
            fs::create_directory_symlink(d.root, folder(a));
        });
        NO(d.build(), "");
        CHECK(fs::exists(d.root / "secret.glb"));
    }
    SECTION("a link further up the way") {
        OK(d.inspect());
        lie("take", [&](const json&) {
            fs::rename(d.project / "art/performances", d.root / "elsewhere");
            fs::create_directory_symlink(d.root / "elsewhere", d.project / "art/performances");
        });
        NO(d.build(), "not a folder of the project's");
        CHECK_FALSE(fs::exists(d.root / "elsewhere/body/wait/take-001"));
        fs::remove(d.project / "art/performances");
    }
    SECTION("another clip than was asked for") {
        OK(d.inspect());
        lie("take", [&](const json& a) {
            json j = readJson(folder(a) / "made.json");
            j["clip"] = "other";
            put(folder(a) / "made.json", j.dump());
        });
        NO(d.build(), "another clip");
    }
    SECTION("a published file without the character's own clip") {
        OK(d.inspect());
        OK(d.build());
        lie("publish", [&](const json& a) {
            fs::rename(writeRigGlb("less", biped::joints(), {clipOf("wait", d.pose, 61)}), folder(a) / "model.glb");
        });
        NO(d.call("performance.publish", {{"character", "body"}, {"name", "wait"}}), "has no clip 'Idle'");
        CHECK_FALSE(fs::exists(d.project / "art/out/body_performance.glb"));
        CHECK_FALSE(fs::exists(d.project / "art/performances/body/published.json"));
    }
    SECTION("a published file whose performance is another one") {
        OK(d.inspect());
        OK(d.build());
        lie("publish", [&](const json& a) {
            const PoseAt off = [](double t) { return atEase(t, 0.05f); };
            fs::rename(writeRigGlb("off", biped::joints(), {clipOf("Idle", d.idle, 31), clipOf("wait", off, 61)}), folder(a) / "model.glb");
        });
        NO(d.call("performance.publish", {{"character", "body"}, {"name", "wait"}}), "mm off");
    }
    d.after = [](const std::string&, const json&) {};
    d.tidy();
}

TEST_CASE("records under art/ may have been written by any run", "[ai][character][adr3283]") {
    Desk d("records");
    OK(d.inspect());
    OK(d.build());
    const fs::path record = d.project / "art/characters/body/character.json";
    const json good = readJson(record);
    const auto with = [&](const std::function<void(json&)>& change) {
        json j = good;
        change(j);
        put(record, j.dump());
        return d.build();
    };
    NO(with([&](json& j) { j["model"] = "../secret.glb"; }), "not in the project");
    NO(with([](json& j) { j["roles"]["joints"]["x"] = "y"; }), "cannot be read");
    NO(with([](json& j) { j["unit"] = -1; }), "cannot be read");
    NO(with([](json& j) { j["clips"] = "all"; }), "cannot be read");
    put(record, good.dump());
    put(d.project / "art/performances/body/published.json", R"({"asset": "../../x", "takes": {}})");
    NO(d.call("performance.publish", {{"character", "body"}, {"name", "wait"}}), "cannot be read");
    put(d.project / "art/performances/body/published.json", R"({"asset": "x", "takes": {"../wait": 1}})");
    NO(d.call("performance.publish", {{"character", "body"}, {"name", "wait"}}), "cannot be read");
    // The character's folder is a link out of the project.
    fs::rename(d.project / "art/characters/body", d.root / "moved");
    fs::create_directory_symlink(d.root / "moved", d.project / "art/characters/body");
    NO(d.build(), "not a folder of the project's");
    d.tidy();
}

TEST_CASE("a take with findings is published only when they are accepted by name", "[ai][character][adr3283]") {
    Desk d("accept");
    d.pose = [](double t) {
        auto p = atEase(t);
        p[biped::Head].rotation = glm::angleAxis(t > 1.0 ? 1.2f : 0.0f, glm::vec3(0.0f, 1.0f, 0.0f));
        return p;
    };
    OK(d.inspect());
    const auto made = d.build();
    OK(made);
    CHECK(made.result.at("check").at("clean") == false);
    NO(d.call("performance.publish", {{"character", "body"}, {"name", "wait"}}), "not fit to publish");
    NO(d.call("performance.publish", {{"character", "body"}, {"name", "wait"}, {"accept", {"floor"}}}), "not fit to publish");
    OK(d.call("performance.publish", {{"character", "body"}, {"name", "wait"}, {"accept", {"turn"}}}));
}

TEST_CASE("the tools are the art lane's, under Blender", "[ai][character][adr3283]") {
    for (const ai::CharacterToolSpec& s : ai::characterToolSpecs()) {
        const ai::ArtToolSpec* art = ai::findArtTool(s.name);
        REQUIRE(art != nullptr);
        CHECK(art->app == "blender");
        CHECK(art->launchesApp == s.launchesApp);
    }
    int defined = 0;
    for (const ai::Tool& t : ai::artToolDefinitions()) {
        defined += ai::isCharacterTool(t.definition.name) ? 1 : 0;
    }
    CHECK(defined == 7);
}

TEST_CASE("a run that failed says what went wrong, not where in a script", "[ai][character][adr3283]") {
    Desk d("failed");
    d.run = [](const std::string&, const json&, int) {
        api::CallResult r;
        r.success = false;
        r.error = ai::ToolError{ai::ToolErrorCode::Internal, "Blender: line 10: _answer = jobs['motion'](1)\nValueError: walk.glb has 2 clips, say which: A, B",
                                 "fix the script and run it again", json::object()};
        return r;
    };
    const auto r = d.inspect();
    REQUIRE_FALSE(r.success);
    CHECK(r.error->message == "walk.glb has 2 clips, say which: A, B");
    CHECK(r.error->code == ai::ToolErrorCode::InvalidArguments);
    CHECK(r.error->recovery.find("script") == std::string::npos);
    d.tidy();
}
