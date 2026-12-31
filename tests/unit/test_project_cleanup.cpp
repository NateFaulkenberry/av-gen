// ADR-3385: the part of the automatic clean-up that decides. Every project here is made up; nothing touches a disk.
#include "app/project_cleanup.hpp"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>

using namespace avgen::app::cleanup;

namespace {

constexpr std::int64_t kRound = 100'000;
constexpr std::uint64_t kBig = 5'000'000;

// Five rounds; round n starts at n * kRound. Every file is dated inside the round that made it.
struct World {
    Facts f;
    explicit World(int rounds = 5) {
        for (int n = 1; n <= rounds; ++n) {
            f.rounds.push_back({n, n * kRound});
        }
    }
    World& file(const std::string& path, int round, std::uint64_t bytes = 1000) {
        f.files.push_back({path, bytes, (round * kRound) + 10, true});
        return *this;
    }
    World& made(const std::string& path, int round, MadeKind kind, std::uint64_t bytes = 1000, bool byStudio = true, double seconds = 0.0) {
        file(path, round, bytes);
        Made m{path, bytes, "sha:" + path, round, kind, byStudio, std::to_string(round * kRound), seconds, {}};
        if (kind != MadeKind::AgentFile && kind != MadeKind::Crop) {
            m.record = path + ".avgen-render.json";
            f.files.push_back({m.record, 300, (round * kRound) + 11, true});
        }
        f.made.push_back(m);
        return *this;
    }
    World& agent(const std::string& path, int round, std::uint64_t bytes = 1000) { return made(path, round, MadeKind::AgentFile, bytes); }
    World& asset(const std::string& path, int round, const std::string& source = {}, const std::string& sha = {}, bool byStudio = true) {
        file(path, round);
        f.imports.push_back({path, sha.empty() ? "sha:" + path : sha, source, byStudio, round});
        return *this;
    }
    World& scene(const std::string& text) {
        f.documents.push_back({"cave.scene.json", text});
        return *this;
    }
    [[nodiscard]] Plan plan(Level level = Level::Balanced) const {
        const Plan p = planCleanup(f, level);
        REQUIRE(p.refused.empty());
        REQUIRE(p.items.size() == f.files.size()); // one verdict a file, always
        return p;
    }
    [[nodiscard]] Action of(const std::string& path, Level level = Level::Balanced) const {
        const Plan p = plan(level);
        const Item* i = p.find(path);
        REQUIRE(i != nullptr);
        INFO(path << ": " << i->reason);
        return i->action;
    }
};
constexpr std::array kLevels{Level::Least, Level::Balanced, Level::More};

} // namespace

TEST_CASE("the clean-up never removes what has no sure origin", "[cleanup]") {
    World w;
    w.file("renders/mine.png", 1);                                          // no record
    w.made("renders/theirs.png", 1, MadeKind::Still, 1000, false);          // a person's render
    w.made("renders/edited.png", 1, MadeKind::Still);                       // recorded, then changed
    w.f.files[w.f.files.size() - 2].bytes = 999;
    w.file("art/work/photo.npz", 1);
    w.file("takes/one/controls.json", 1).file("audio/song.wav", 1).file("notes.txt", 1).file("references/web/a.jpg", 1);
    w.agent("audio/made.wav", 1); // even an agent's file, outside the folders Studio builds in
    w.made("renders/linked.png", 1, MadeKind::Still);
    w.f.files[w.f.files.size() - 2].plain = false;
    w.agent("art/work/caf\xc3\xa9.npz", 1);
    for (const Level l : kLevels) {
        const Plan p = w.plan(l);
        for (const Item& i : p.items) {
            INFO(i.path);
            CHECK(i.action == Action::Keep);
        }
    }
}

TEST_CASE("nothing is removed when something could not be read", "[cleanup]") {
    World w;
    w.made("renders/checks/a.png", 1, MadeKind::Still);
    REQUIRE(w.of("renders/checks/a.png", Level::Least) == Action::Go);
    w.f.problems.push_back("a render's record could not be read");
    const Plan p = planCleanup(w.f, Level::Least);
    CHECK(p.items.empty());
    CHECK(p.refused == "a render's record could not be read");
    Facts none;
    CHECK_FALSE(planCleanup(none, Level::Least).refused.empty());
}

TEST_CASE("frames of a motion check go at every level once their round is over", "[cleanup]") {
    World w;
    for (int i = 0; i < 6; ++i) {
        const std::string n = "/frame_00000" + std::to_string(i) + ".png";
        w.made("renders/checks/old" + n, 4, MadeKind::Frame).made("renders/checks/now" + n, 5, MadeKind::Frame);
    }
    w.f.marks.push_back({"/somewhere/else/cave/renders/checks/old/frame_000000.png", 3, 0.1}); // the folder's first frame, and a number
    w.f.approvedPictures.push_back("renders/checks/old/frame_000005.png");
    for (const Level l : kLevels) {
        CHECK(w.of("renders/checks/old/frame_000001.png", l) == Action::Go);
        CHECK(w.of("renders/checks/old/frame_000003.png", l) == Action::Keep);
        CHECK(w.of("renders/checks/old/frame_000005.png", l) == Action::Keep);
        CHECK(w.of("renders/checks/now/frame_000001.png", l) == Action::Keep);
    }
    SECTION("a mark is found after the first frame is gone") {
        std::erase_if(w.f.files, [](const File& f) { return f.path == "renders/checks/old/frame_000000.png"; });
        CHECK(w.of("renders/checks/old/frame_000003.png") == Action::Keep);
    }
}

TEST_CASE("the name a project gives its rendered frames does not name every frame in it", "[cleanup]") {
    World w;
    w.made("renders/checks/old/frame_000001.png", 1, MadeKind::Frame);
    w.scene(R"({"render": {"directory": "renders", "pattern": "frame_{:06d}.png"}})");
    CHECK(w.of("renders/checks/old/frame_000001.png") == Action::Go);
    // With its folder, a pattern names the files in it.
    w.scene(R"({"footage": "renders/checks/old/frame_%06d.png"})");
    CHECK(w.of("renders/checks/old/frame_000001.png") == Action::Keep);
}

TEST_CASE("the three levels keep different amounts of the past", "[cleanup]") {
    World w;
    for (int n = 1; n <= 5; ++n) {
        const std::string r = std::to_string(n);
        for (int i = 0; i < 6; ++i) {
            w.made("renders/checks/r" + r + "_" + std::to_string(i) + ".png", n, MadeKind::Still);
        }
        for (int i = 1; i <= 4; ++i) {
            w.made("renders/checks/c" + r + "_" + std::to_string(i) + ".mp4", n, MadeKind::Clip, 1000, true, i * 5.0);
            w.made("renders/review/it" + r + "-" + std::to_string(i) + ".png", n, MadeKind::Still);
            w.f.reviewPictures[n].push_back("renders/review/it" + r + "-" + std::to_string(i) + ".png");
        }
    }
    const auto count = [&](Level l, int round, Action a, const std::string& ext) {
        const Plan p = w.plan(l);
        return std::count_if(p.items.begin(), p.items.end(), [&](const Item& i) {
            return i.action == a && i.path.ends_with(ext) && (i.path.contains("r" + std::to_string(round) + "_") || i.path.contains("c" + std::to_string(round) + "_") || i.path.contains("it" + std::to_string(round) + "-"));
        });
    };
    for (const Level l : kLevels) { // the round in hand, whole
        CHECK(count(l, 5, Action::Keep, ".png") == 10);
        CHECK(count(l, 5, Action::Keep, ".mp4") == 4);
        CHECK(count(l, 4, Action::Keep, ".mp4") >= 1);
    }
    CHECK(count(Level::Balanced, 4, Action::Keep, ".mp4") == 1);
    CHECK(w.of("renders/checks/c4_4.mp4") == Action::Keep); // the longest
    CHECK(count(Level::Balanced, 4, Action::Small, ".png") == 4);
    CHECK(count(Level::Balanced, 4, Action::Go, ".png") == 6);
    CHECK(count(Level::Balanced, 3, Action::Keep, ".mp4") + count(Level::Balanced, 2, Action::Keep, ".mp4") + count(Level::Balanced, 1, Action::Keep, ".mp4") == 2);
    CHECK(count(Level::Balanced, 3, Action::Small, ".png") == 4);
    CHECK(count(Level::Balanced, 1, Action::Small, ".png") == 0);
    CHECK(count(Level::Least, 4, Action::Small, ".png") == 4);
    CHECK(count(Level::Least, 3, Action::Go, ".mp4") == 4);
    CHECK(count(Level::Least, 3, Action::Go, ".png") == 10);
    for (const int n : {3, 4}) { // More: the last three rounds as made
        CHECK(count(Level::More, n, Action::Keep, ".png") == 10);
        CHECK(count(Level::More, n, Action::Keep, ".mp4") == 4);
    }
    for (const int n : {1, 2}) {
        CHECK(count(Level::More, n, Action::Keep, ".mp4") == 2);
        CHECK(count(Level::More, n, Action::Small, ".png") == 4);
    }
    const auto after = [&](Level l) { return w.plan(l).bytesAfter(); };
    CHECK(after(Level::Least) < after(Level::Balanced));
    CHECK(after(Level::Balanced) < after(Level::More));
}

TEST_CASE("what the project names stays", "[cleanup]") {
    World w;
    w.agent("art/work/ground.npz", 1).made("renders/checks/plate.png", 1, MadeKind::Still).agent("art/work/a b.npz", 1);
    w.agent("art/footage/walk/f_0001.jpg", 1).agent("art/footage/run/f_0001.jpg", 1).agent("art/footage/seq/f_0001.jpg", 1);
    w.made("renders/checks/undone.png", 1, MadeKind::Still);
    for (const Item& i : w.plan(Level::Least).items) {
        CHECK(i.action == Action::Go);
    }
    w.scene(R"({"x":"art/work/ground.npz","y":"art/work/a b.npz","clip":"art/footage/walk","sheet":"art/footage/seq/f_%04d.jpg"})");
    w.f.documents.push_back({".avgen/history/one/cave.json", R"(["RENDERS/checks/Plate.PNG"])"}); // the disk ignores case
    w.f.documents.push_back({"", R"({"texture":"/Users/x/cave/renders/checks/undone.png"})"});    // what Undo can bring back
    for (const char* p : {"art/work/ground.npz", "art/work/a b.npz", "art/footage/walk/f_0001.jpg", "art/footage/seq/f_0001.jpg", "renders/checks/plate.png", "renders/checks/undone.png"}) {
        CHECK(w.of(p, Level::Least) == Action::Keep);
    }
    CHECK(w.of("art/footage/run/f_0001.jpg", Level::Least) == Action::Go);
}

TEST_CASE("approved and marked pictures stay, also when only their words name them", "[cleanup]") {
    World w;
    w.made("renders/checks/portal_83s_v2.png", 1, MadeKind::Still).made("renders/checks/dome.png", 1, MadeKind::Still);
    w.made("renders/checks/note.png", 1, MadeKind::Still).made("renders/checks/walk.mp4", 1, MadeKind::Clip, 1000, true, 3.0);
    w.made("renders/checks/walk2.mp4", 1, MadeKind::Clip, 1000, true, 9.0).made("renders/checks/walk3.mp4", 1, MadeKind::Clip, 1000, true, 9.0);
    w.f.approvedTexts.push_back("the geode, as in portal_83s_v2");
    w.f.approvedPictures.push_back("renders/checks/dome.png");
    w.f.marks.push_back({"renders/checks/note.png", std::nullopt, std::nullopt});
    w.f.marks.push_back({"renders/checks/walk.mp4", 18, 0.6});
    for (const Level l : kLevels) {
        CHECK(w.of("renders/checks/portal_83s_v2.png", l) == Action::Keep);
        CHECK(w.of("renders/checks/dome.png", l) == Action::Keep);
        CHECK(w.of("renders/checks/note.png", l) == Action::Keep);
        const Plan p = w.plan(l);
        const Item& clip = *p.find("renders/checks/walk.mp4");
        CHECK(clip.action == Action::Go);
        CHECK(clip.clipFrames == std::vector<double>{0.6}); // its marked moment is saved first
        // Its record says what the kept moment shows: without it no list finds the picture.
        CHECK(p.find("renders/checks/walk.mp4.avgen-render.json")->action == Action::Keep);
    }
}

TEST_CASE("the record of a clip stays as long as a picture of a marked moment does, also when the clip has gone", "[cleanup]") {
    World w;
    w.made("renders/checks/walk.mp4", 1, MadeKind::Clip, 1000, true, 3.0).made("renders/checks/run.mp4", 1, MadeKind::Clip, 1000, true, 3.0);
    for (const char* clip : {"renders/checks/walk.mp4", "renders/checks/run.mp4"}) { // both removed by an earlier clean-up
        std::erase_if(w.f.files, [&](const File& f) { return f.path == clip; });
    }
    const std::string moment = std::string(kSmallCopies) + "/" + avgen::assets::markedCopyName("renders/checks/walk.mp4", 0.6);
    w.file(moment, 1);
    for (const Level l : kLevels) {
        CHECK(w.of(moment, l) == Action::Keep);
        CHECK(w.of("renders/checks/walk.mp4.avgen-render.json", l) == Action::Keep);
        CHECK(w.of("renders/checks/run.mp4.avgen-render.json", l) == Action::Go);
    }
}

TEST_CASE("a model's own source, its newest real version and what they link to stay", "[cleanup]") {
    World w;
    w.agent("art/src/blender/rock.blend", 1, 90'000);            // the model's own file, an empty scene
    w.agent("art/src/blender/rock-2.blend", 1, kBig).agent("art/src/blender/rock-3.blend", 2, kBig);
    w.agent("art/src/blender/rock-4.blend", 3, 85'000);          // the newest, and empty
    w.agent("art/work/lib/stone.blend", 1, kBig).agent("art/work/lib/stone_col.png", 1).agent("art/work/lib/other.png", 1);
    w.f.links["art/src/blender/rock.blend"] = {};
    w.f.links["art/src/blender/rock-3.blend"] = {"//../../work/lib/stone.blend"};
    w.f.links["art/work/lib/stone.blend"] = {"//stone_col.png"};
    CHECK(w.of("art/src/blender/rock.blend") == Action::Keep);
    CHECK(w.of("art/src/blender/rock-3.blend") == Action::Keep);
    CHECK(w.of("art/src/blender/rock-2.blend") == Action::Go);
    CHECK(w.of("art/src/blender/rock-4.blend") == Action::Go);
    CHECK(w.of("art/work/lib/stone.blend") == Action::Keep);
    CHECK(w.of("art/work/lib/stone_col.png") == Action::Keep);
    CHECK(w.of("art/work/lib/other.png") == Action::Go);
    CHECK(w.plan().unread.empty());
    CHECK(w.of("art/src/blender/rock-3.blend", Level::Least) == Action::Go); // no model in the project comes from it
    SECTION("links not given yet are asked for") {
        w.f.links.erase("art/src/blender/rock-3.blend");
        CHECK(w.plan().unread == std::vector<std::string>{"art/src/blender/rock-3.blend"});
    }
    SECTION("a source that cannot be read protects everything it might use") {
        w.f.links.erase("art/src/blender/rock-3.blend");
        w.f.unreadableSources.insert("art/src/blender/rock-3.blend");
        CHECK(w.of("art/work/lib/other.png") == Action::Keep);
        CHECK(w.of("art/src/blender/rock-2.blend") == Action::Keep);
    }
}

TEST_CASE("the source the asset list names for a model in the scene stays at every level", "[cleanup]") {
    World w;
    w.agent("art/src/blender/dome_try-7.blend", 1, kBig).agent("art/src/blender/dome_try-8.blend", 2, kBig);
    w.f.links["art/src/blender/dome_try-7.blend"] = w.f.links["art/src/blender/dome_try-8.blend"] = {};
    w.asset("assets/models/dome.glb", 1, "art/src/blender/dome_try-7.blend").scene(R"({"asset":"asset://project/models/dome.glb"})");
    for (const Level l : kLevels) {
        CHECK(w.of("assets/models/dome.glb", l) == Action::Keep);
        CHECK(w.of("art/src/blender/dome_try-7.blend", l) == Action::Keep);
    }
}

TEST_CASE("a copy of a model goes only while its twin stays", "[cleanup]") {
    World w;
    const auto pair = [&](const std::string& name, int round) {
        w.agent("art/out/" + name + ".glb", round);
        w.f.made.back().sha256 = "sha:" + name;
        w.asset("assets/models/" + name + ".glb", round, "art/src/blender/" + name + ".blend", "sha:" + name);
    };
    pair("used", 1);
    pair("spare", 1);  // nothing names it; its source stays
    pair("orphan", 1); // nothing names it, and it has no source
    pair("lately", 4);
    w.scene(R"(["assets/models/used.glb"])");
    w.agent("art/src/blender/spare.blend", 1, kBig);
    w.f.links["art/src/blender/spare.blend"] = {"thing:other"};
    CHECK(w.of("assets/models/spare.glb") == Action::Keep); // the source no longer holds it: one of the two stays
    w.f.links["art/src/blender/spare.blend"] = {"thing:Spare"};
    const Plan p = w.plan();
    const auto copy = [&](const std::string& n) { return *p.find("art/out/" + n + ".glb"); };
    const auto twin = [&](const std::string& n) { return *p.find("assets/models/" + n + ".glb"); };
    CHECK(twin("used").action == Action::Keep);
    CHECK(copy("used").action == Action::Go);
    CHECK(copy("used").reason == "a copy of a file in assets");
    CHECK(copy("used").needs == std::vector<std::string>{"assets/models/used.glb"});
    CHECK(copy("used").twinSha256 == "sha:used");
    CHECK(twin("spare").action == Action::Go);
    CHECK(copy("spare").action == Action::Go);
    CHECK(copy("spare").reason == twin("spare").reason);
    CHECK(copy("spare").reason != copy("used").reason);
    CHECK(twin("spare").needs == std::vector<std::string>{"art/src/blender/spare.blend"});
    CHECK(twin("orphan").action == Action::Keep); // one of the two stays
    CHECK(copy("orphan").action == Action::Go);
    CHECK(twin("lately").action == Action::Keep); // it may not have been placed yet
    // At the least, the sources of models outside the scene go; the model itself is then what is left of it.
    const Plan least = w.plan(Level::Least);
    CHECK(least.find("art/src/blender/spare.blend")->action == Action::Go);
    CHECK(least.find("assets/models/spare.glb")->action == Action::Keep);
    // Whatever the level: a copy that goes for its twin's sake has a twin that stays, and what a file needs stays.
    for (const Level l : kLevels) {
        const Plan each = w.plan(l);
        for (const Item& i : each.items) {
            for (const std::string& n : i.needs) {
                INFO(i.path << " needs " << n);
                CHECK(each.find(n)->action == Action::Keep);
            }
        }
    }
}

TEST_CASE("a model somebody else brought in stays", "[cleanup]") {
    World w;
    w.asset("assets/models/theirs.glb", 1, "art/src/blender/theirs.blend", {}, false);
    w.agent("art/src/blender/theirs.blend", 1, kBig);
    w.f.links["art/src/blender/theirs.blend"] = {"thing:theirs"}; // it could be made again, and is still theirs
    for (const Level l : kLevels) {
        CHECK(w.of("assets/models/theirs.glb", l) == Action::Keep);
    }
}

TEST_CASE("the previous round's working data stays, except at the least", "[cleanup]") {
    World w;
    for (const char* e : {".npz", ".npy", ".pkl", ".glb"}) {
        w.agent("art/work/cave/now" + std::string(e), 4).agent("art/work/cave/then" + std::string(e), 3);
        CHECK(w.of("art/work/cave/now" + std::string(e)) == Action::Keep);
        CHECK(w.of("art/work/cave/now" + std::string(e), Level::More) == Action::Keep);
        CHECK(w.of("art/work/cave/now" + std::string(e), Level::Least) == Action::Go);
        CHECK(w.of("art/work/cave/then" + std::string(e)) == Action::Go);
    }
    w.agent("art/work/cave/look.png", 4);
    CHECK(w.of("art/work/cave/look.png") == Action::Go); // a picture is not working data
    w.agent("art/work/cave/build.py", 1);
    CHECK(w.of("art/work/cave/build.py", Level::Least) == Action::Keep);
}

TEST_CASE("a script of the round before keeps its data and models, not its pictures, and nothing at the least", "[cleanup]") {
    World w;
    for (const char* round : {"now", "before"}) {
        const std::string d = std::string("art/work/") + round;
        w.agent(d + "/data.npz", 1).agent(d + "/look.png", 1).agent(d + "/part.glb", 1);
        w.agent("art/work/tools/" + std::string(round) + "/make.py", round == std::string("now") ? 5 : 4);
        w.f.scripts.push_back({"art/work/tools/" + std::string(round) + "/make.py", "D='art/work/" + std::string(round) + "'"});
    }
    for (const Level l : kLevels) {
        CHECK(w.of("art/work/now/data.npz", l) == Action::Keep);
        CHECK(w.of("art/work/now/look.png", l) == Action::Keep);
        CHECK(w.of("art/work/before/look.png", l) == Action::Go);
        const Action data = l == Level::Least ? Action::Go : Action::Keep;
        CHECK(w.of("art/work/before/data.npz", l) == data);
        CHECK(w.of("art/work/before/part.glb", l) == data);
    }
}

TEST_CASE("a script of the last two rounds keeps the files, folders and patterns it names", "[cleanup]") {
    World w;
    w.agent("art/work/walls/a.npz", 1).agent("art/work/roof/part_7.npz", 1).agent("art/work/roof/other.npz", 1);
    w.agent("art/work/floor/heights.npy", 1).agent("art/work/old/z.npz", 1);
    w.agent("art/work/new/build.py", 5).agent("art/work/old/build.py", 2);
    w.f.scripts.push_back({"art/work/new/build.py", "D='art/work/walls'\nnp.load(f\"art/work/roof/part_{i}.npz\")\nopen('../floor/heights.npy')\n"});
    w.f.scripts.push_back({"art/work/old/build.py", "np.load('art/work/old/z.npz')"});
    for (const Level l : kLevels) {
        CHECK(w.of("art/work/walls/a.npz", l) == Action::Keep);
        CHECK(w.of("art/work/roof/part_7.npz", l) == Action::Keep);
        CHECK(w.of("art/work/floor/heights.npy", l) == Action::Keep);
        CHECK(w.of("art/work/roof/other.npz", l) == Action::Go);
        CHECK(w.of("art/work/old/z.npz", l) == Action::Go); // an old round's script
    }
}

TEST_CASE("materials nothing uses go only at the least", "[cleanup]") {
    World w;
    w.agent("art/materials/moss/moss_col.png", 1);
    CHECK(w.of("art/materials/moss/moss_col.png", Level::More) == Action::Keep);
    CHECK(w.of("art/materials/moss/moss_col.png", Level::Balanced) == Action::Keep);
    CHECK(w.of("art/materials/moss/moss_col.png", Level::Least) == Action::Go);
}

TEST_CASE("a reviewer's old cut-outs go only from their own folder and by the tool's own names", "[cleanup]") {
    World w;
    w.made("renders/checks/cave_35.png", 1, MadeKind::Still);
    const std::string crops = "renders/visual-review/crops/";
    w.file(crops + "cave_35-2.png", 1).file(crops + "cave_35.png", 1).file(crops + "holiday-2.png", 1).file(crops + "cave_35-x.png", 1);
    w.file("renders/visual-review/cave_35-2.png", 1).file(crops + "more/cave_35-2.png", 1).file(crops + "cave_35-9.png", 5).file(crops + "cave_35-4.png", 1);
    w.f.marks.push_back({crops + "cave_35-4.png", std::nullopt, std::nullopt});
    w.made("renders/visual-review/crops/new-1.png", 2, MadeKind::Crop); // recorded
    CHECK(w.of(crops + "cave_35-2.png") == Action::Go);
    CHECK(w.of(crops + "new-1.png") == Action::Go);
    for (const std::string& p : {crops + "cave_35.png", crops + "holiday-2.png", crops + "cave_35-x.png", std::string("renders/visual-review/cave_35-2.png"),
                                 crops + "more/cave_35-2.png", crops + "cave_35-9.png", crops + "cave_35-4.png"}) {
        CHECK(w.of(p, Level::Least) == Action::Keep);
    }
}

TEST_CASE("a render's record stays as long as anything it made", "[cleanup]") {
    World w;
    w.made("renders/checks/a.png", 1, MadeKind::Still).made("renders/checks/b.png", 1, MadeKind::Still);
    w.f.approvedPictures.push_back("renders/checks/b.png");
    CHECK(w.of("renders/checks/a.png.avgen-render.json", Level::Least) == Action::Go);
    CHECK(w.of("renders/checks/b.png.avgen-render.json", Level::Least) == Action::Keep);
}

TEST_CASE("a file touched since the round began stays", "[cleanup]") {
    World w;
    w.made("renders/checks/a.png", 1, MadeKind::Still);
    w.f.files.front().modified = (5 * kRound) + 1;
    CHECK(w.of("renders/checks/a.png", Level::Least) == Action::Keep);
}

TEST_CASE("small copies are thrown out with their round, marked ones never", "[cleanup]") {
    World w;
    w.made("renders/review/it4-1.png", 4, MadeKind::Still);
    const std::string kept = std::string(kSmallCopies) + "/";
    w.file(kept + smallCopyName("renders/review/it4-1.png"), 4).file(kept + smallCopyName("renders/review/it1-1.png"), 1);
    w.file(kept + markedCopyName("renders/checks/walk.mp4", 0.6), 1);
    CHECK(w.of(kept + smallCopyName("renders/review/it4-1.png")) == Action::Keep);
    CHECK(w.of(kept + smallCopyName("renders/review/it1-1.png")) == Action::Go);
    CHECK(w.of(kept + markedCopyName("renders/checks/walk.mp4", 0.6), Level::Least) == Action::Keep);
    // The next clean-up: the original is gone and its small copy is what is left, at whatever level it is now.
    std::erase_if(w.f.files, [](const File& f) { return f.path == "renders/review/it4-1.png"; });
    for (const Level l : kLevels) {
        CHECK(w.of(kept + smallCopyName("renders/review/it4-1.png"), l) == Action::Keep);
        CHECK(w.of("renders/review/it4-1.png.avgen-render.json", l) == Action::Keep);
    }
}

TEST_CASE("file names are found in documents, scripts and addresses", "[cleanup]") {
    const auto has = [](std::string_view text, const std::string& name) {
        const auto n = fileNamesIn(text);
        return std::find(n.begin(), n.end(), name) != n.end();
    };
    CHECK(has(R"({"a":"assets/models/x.glb"})", "assets/models/x.glb"));
    CHECK(has(R"({"a":"assets/models/two words.glb"})", "assets/models/two words.glb"));
    CHECK(has("see renders/a.png.", "renders/a.png"));
    CHECK(has("uri=tex%20one.png", "tex one.png"));
    CHECK(has("f'out/{name}_{i:03d}.npz'", "out/*_*.npz"));
    CHECK(has("don't open 'art/work/x.npz'", "art/work/x.npz")); // an apostrophe opens nothing
    CHECK(globMatch("part_*.npz", "part_12.npz"));
    CHECK_FALSE(globMatch("part_*.npz", "parts.npz"));
}

TEST_CASE("every marked moment of a clip is saved, however it was noted", "[cleanup]") {
    World w;
    w.made("renders/checks/walk.mp4", 1, MadeKind::Clip, 1000, true, 3.0).made("renders/checks/better.mp4", 1, MadeKind::Clip, 1000, true, 9.0);
    w.made("renders/checks/better2.mp4", 1, MadeKind::Clip, 1000, true, 9.0);
    w.f.made[0].fps = 30.0;
    const auto mark = [&](std::optional<std::int64_t> frame, std::optional<double> at, bool open = false) {
        w.f.marks.push_back({"renders/checks/walk.mp4", frame, at, open});
    };
    mark(18, 0.6);
    mark(45, std::nullopt); // only its frame
    mark(66, 2.2);
    for (const Level l : kLevels) {
        const Plan p = w.plan(l);
        CHECK(p.find("renders/checks/walk.mp4")->action == Action::Go);
        CHECK(p.find("renders/checks/walk.mp4")->clipFrames == std::vector<double>{0.6, 1.5, 2.2});
    }
    SECTION("the clip stays when a moment cannot be told") { mark(std::nullopt, std::nullopt); }
    SECTION("the clip stays when its speed is not known") { w.f.made[0].fps = 0.0; }
    SECTION("the clip stays while a note on it is not sent") { mark(30, 1.0, true); }
    if (w.f.marks.size() == 4 || w.f.made[0].fps == 0.0) {
        CHECK(w.of("renders/checks/walk.mp4", Level::Least) == Action::Keep);
    }
}

TEST_CASE("a small copy the person marks stays when its round is long over", "[cleanup]") {
    World w;
    const std::string kept = std::string(kSmallCopies) + "/";
    w.file(kept + smallCopyName("renders/checks/a.png"), 1).file(kept + smallCopyName("renders/checks/b.png"), 1);
    w.f.marks.push_back({kept + smallCopyName("renders/checks/a.png"), std::nullopt, std::nullopt});
    CHECK(w.of(kept + smallCopyName("renders/checks/a.png"), Level::Least) == Action::Keep);
    CHECK(w.of(kept + smallCopyName("renders/checks/b.png"), Level::Least) == Action::Go);
}

TEST_CASE("the clip kept of a round is its last full-length final, not a later check", "[cleanup]") {
    World w;
    int made = 0;
    const auto clip = [&](const std::string& name, int round, double seconds, bool final, std::uint64_t pixels) {
        w.made("renders/checks/" + name + ".mp4", round, MadeKind::Clip, 1000, true, seconds);
        Made& m = w.f.made.back();
        m.at = std::to_string((round * 1'000'000) + made++); // in the order they are written here
        m.final = final;
        m.pixels = pixels;
    };
    constexpr std::uint64_t kHd = 1920 * 1080, kSmall = 1280 * 720;
    clip("journey_v1", 4, 90.0, true, kHd);
    clip("journey", 4, 91.0, true, kHd); // the one
    clip("journey_small", 4, 91.0, true, kSmall);
    clip("journey_check", 4, 91.5, false, kHd);
    clip("portal", 4, 14.0, true, kHd);
    clip("garden", 4, 3.0, true, kHd);
    for (const Level l : {Level::Least, Level::Balanced}) {
        for (const char* n : {"journey_v1", "journey_small", "journey_check", "portal", "garden"}) {
            CHECK(w.of("renders/checks/" + std::string(n) + ".mp4", l) == Action::Go);
        }
        CHECK(w.of("renders/checks/journey.mp4", l) == Action::Keep);
    }
    SECTION("of the older rounds, the best of each comes before a second one of a round") {
        clip("cut_a", 3, 60.0, true, kHd);
        clip("cut", 3, 58.0, true, kHd); // later, and as good as full-length
        clip("test", 2, 20.0, false, kHd);
        clip("tiny", 1, 2.0, false, kHd);
        CHECK(w.of("renders/checks/cut.mp4") == Action::Keep);
        CHECK(w.of("renders/checks/test.mp4") == Action::Keep);
        CHECK(w.of("renders/checks/cut_a.mp4") == Action::Go);
        CHECK(w.of("renders/checks/tiny.mp4") == Action::Go);
        CHECK(w.of("renders/checks/cut.mp4", Level::Least) == Action::Go);
    }
}

TEST_CASE("every performance take stays, published or not", "[cleanup]") {
    World w;
    w.agent("art/performances/hero/walk/take-001/take.glb", 1).agent("art/performances/hero/walk/take-002/take.glb", 1);
    w.agent("art/performances/hero/walk/take-001/performance.json", 1);
    for (const Level l : kLevels) {
        CHECK(w.of("art/performances/hero/walk/take-001/take.glb", l) == Action::Keep);
        CHECK(w.of("art/performances/hero/walk/take-002/take.glb", l) == Action::Keep);
    }
}

TEST_CASE("the data a source script names stays, whatever its round", "[cleanup]") {
    World w;
    for (const char* f : {"art/work/walls/weld.npz", "art/work/walls/heights.npy", "art/work/walls/plants.pkl", "art/work/walls/shell.obj",
                          "art/work/walls/maps/shell_normal.png", "art/work/walls/shell_height.png", "art/work/walls/look.png",
                          "art/work/walls/shell.glb", "art/work/loose/spare.npz", "art/work/copies/copy.npz"}) {
        w.agent(f, 1);
    }
    w.agent("art/src/blender/build.py", 1).agent("art/work/copies/build.py", 1);
    w.f.scripts.push_back({"art/src/blender/build.py", "W='art/work/walls'\nfor n in ('weld.npz','heights.npy','plants.pkl','shell.obj','maps/shell_normal.png',"
                                                      "'shell_height.png','shell.glb'):\n    load(W, n)\n"});
    w.f.scripts.push_back({"art/work/copies/build.py", "load('art/work/copies/copy.npz')"}); // not a source: its round rules
    for (const Level l : kLevels) {
        for (const char* f : {"art/work/walls/weld.npz", "art/work/walls/heights.npy", "art/work/walls/plants.pkl", "art/work/walls/shell.obj",
                              "art/work/walls/maps/shell_normal.png", "art/work/walls/shell_height.png"}) {
            CHECK(w.of(f, l) == Action::Keep);
        }
        for (const char* f : {"art/work/walls/look.png", "art/work/walls/shell.glb", "art/work/loose/spare.npz", "art/work/copies/copy.npz"}) {
            CHECK(w.of(f, l) == Action::Go);
        }
    }
}

TEST_CASE("a data address is never read as a path, and a long path costs its depth, not its square", "[cleanup]") {
    World w;
    w.agent("art/work/walls/a.npz", 1);
    std::string slashes;
    for (int i = 0; i < 3000; ++i) {
        slashes += "Ab/";
    }
    SECTION("a data address") {
        w.scene(R"({"uri":"data:application/octet-stream;base64,)" + slashes + R"("})");
        CHECK(w.plan().folderLookups == 0);
    }
    SECTION("a string of very many parts") {
        w.scene(R"({"uri":")" + slashes + R"("})");
        CHECK(w.plan().folderLookups <= 16);
    }
    SECTION("a folder written at the end of a long path is still found") {
        w.scene(R"({"clip":")" + slashes + R"(art/work/walls"})");
        CHECK(w.of("art/work/walls/a.npz") == Action::Keep);
    }
}

TEST_CASE("planning stops when it is told to", "[cleanup]") {
    World w;
    std::string names = "[";
    for (int i = 0; i < 4000; ++i) {
        const std::string n = "art/work/walls/folder" + std::to_string(i);
        w.agent(n + "/a.npz", 1);
        names += "\"" + n + "\",";
    }
    w.scene(names + "0]");
    int asked = 0;
    const Plan p = planCleanup(w.f, Level::Balanced, [&] { return ++asked >= 3; });
    CHECK(p.refused == "stopped");
    CHECK(p.items.empty());
    CHECK(asked == 3); // nothing asks again once it has said so
    CHECK(p.folderLookups < 1000);
}

namespace {
void clipOf(World& w, const std::string& name, int round, double seconds, std::uint64_t pixels, bool final = false) {
    w.made("renders/" + name + ".mp4", round, MadeKind::Clip, 1000, true, seconds);
    w.f.made.back().pixels = pixels;
    w.f.made.back().final = final;
}
constexpr std::uint64_t kFull = 1920 * 1080, kLow = 640 * 360;
} // namespace

TEST_CASE("a long test clip does not push out finished renders", "[cleanup]") {
    World w;
    clipOf(w, "song_v1", 1, 60.0, kFull);
    clipOf(w, "song_v2", 1, 60.0, kFull);
    clipOf(w, "song_v3", 2, 60.0, kFull);
    clipOf(w, "twenty_changes", 2, 345.0, kLow);
    clipOf(w, "fade_test", 1, 110.0, kLow);
    clipOf(w, "short_look", 3, 10.0, kFull);
    clipOf(w, "last", 4, 30.0, kFull);
    CHECK(w.of("renders/song_v3.mp4") == Action::Keep);
    CHECK(w.of("renders/song_v2.mp4") == Action::Keep);
    CHECK(w.of("renders/song_v1.mp4") == Action::Go);
    CHECK(w.of("renders/twenty_changes.mp4") == Action::Go);
    CHECK(w.of("renders/fade_test.mp4") == Action::Go);
    CHECK(w.of("renders/song_v3.mp4", Level::More) == Action::Keep);
    SECTION("within the round before, too") {
        clipOf(w, "song_v4", 4, 60.0, kFull);
        clipOf(w, "long_test", 4, 400.0, kLow);
        for (const Level l : {Level::Least, Level::Balanced}) {
            CHECK(w.of("renders/song_v4.mp4", l) == Action::Keep);
            CHECK(w.of("renders/long_test.mp4", l) == Action::Go);
        }
    }
}

TEST_CASE("one long render does not set what full length is, and is not lost", "[cleanup]") {
    World w;
    clipOf(w, "whole_show", 1, 600.0, kFull); // the only one of its length
    clipOf(w, "song_v1", 1, 60.0, kFull);
    clipOf(w, "song_v2", 2, 60.0, kFull);
    clipOf(w, "song_v3", 2, 60.0, kFull);
    clipOf(w, "check", 3, 5.0, kFull);
    clipOf(w, "last", 4, 5.0, kFull);
    CHECK(w.of("renders/song_v3.mp4") == Action::Keep);
    CHECK(w.of("renders/whole_show.mp4") == Action::Keep);
    CHECK(w.of("renders/song_v2.mp4") == Action::Keep); // the long one is beside the two, not one of them
    CHECK(w.of("renders/song_v1.mp4") == Action::Go);
    CHECK(w.of("renders/check.mp4") == Action::Go);
}

TEST_CASE("a picture or stage file a source script names stays, unless the script writes it there", "[cleanup]") {
    World w;
    const std::string d = "art/work/walls/";
    for (const char* f : {"atlas_e.png", "sheet_1.png", "sheet_2.png", "stage.blend", "before.png", "preview.png", "out.png", "cv.png",
                          "cli.png", "after.png", "unnamed.png"}) {
        w.agent(d + f, 1);
    }
    w.f.links[d + "stage.blend"] = {};
    w.agent("art/work/copies/old.png", 1).made("renders/plate.png", 1, MadeKind::Still);
    w.agent("art/src/blender/protos.py", 1).agent("art/work/copies/protos.py", 1);
    w.f.scripts.push_back({"art/src/blender/protos.py", "W = 'art/work/walls'\n"
                                                       "atlas = load(W, 'atlas_e.png')\n"
                                                       "for f in glob(W + '/sheet_*.png'): load(f)\n"
                                                       "open_mainfile(filepath='art/work/walls/stage.blend')\n"
                                                       "compare('renders/plate.png')\n"
                                                       "scene.render.filepath = 'art/work/walls/preview.png'\n"
                                                       "Image.open('art/work/walls/before.png').save('art/work/walls/after.png')\n"
                                                       "img.save('art/work/walls/out.png')\n"
                                                       "cv2.imwrite('art/work/walls/cv.png', x)\n"
                                                       "run(['tool', '-o', 'art/work/walls/cli.png'])\n"});
    w.f.scripts.push_back({"art/work/copies/protos.py", "load('art/work/copies/old.png')"}); // not a source
    for (const Level l : kLevels) {
        for (const char* f : {"atlas_e.png", "sheet_1.png", "sheet_2.png", "stage.blend", "before.png"}) {
            CHECK(w.of(d + f, l) == Action::Keep);
        }
        for (const char* f : {"preview.png", "out.png", "cv.png", "cli.png", "after.png", "unnamed.png"}) {
            CHECK(w.of(d + f, l) == Action::Go);
        }
        CHECK(w.of("art/work/copies/old.png", l) == Action::Go);
    }
    CHECK(w.of("renders/plate.png", Level::Least) == Action::Go);
}
