// What an edit is measured against (ADR-3244): every parameter's base at one moment, found again whatever was registered,
// removed or registered anew since.

#include "params/base_record.hpp"

#include <catch2/catch_test_macros.hpp>
#include <glm/glm.hpp>

#include <initializer_list>
#include <map>
#include <string>

using namespace avgen;

namespace {

params::Parameter<float>& number(params::ParameterSet& set, const std::string& path, float value) {
    params::Parameter<float>& p = set.add<float>({.path = path, .defaultValue = value, .hardMin = -100.0f, .hardMax = 100.0f});
    p.setBase(value);
    return p;
}

// What the record says of the set's parameters, by path; the ones it does not know are left out.
std::map<std::string, float> read(const params::ParameterSet& set, const params::BaseRecord& record) {
    std::map<std::string, float> out;
    params::BaseRecord::Walk walk(record);
    for (const params::IParameter* p : set.ordered()) {
        if (const std::size_t entry = walk.entryOf(*p); entry != params::BaseRecord::kNone) {
            CHECK(record.path(entry) == p->path());
            out[p->path()] = record.values(entry)[0];
        }
    }
    return out;
}

} // namespace

TEST_CASE("A record of the values finds each parameter again whatever happened to the others", "[params][adr3244]") {
    params::ParameterSet set;
    for (int i = 0; i < 6; ++i) {
        number(set, "p" + std::to_string(i), static_cast<float>(i));
    }
    const params::BaseRecord record(set);
    REQUIRE(record.size() == 6);
    const std::map<std::string, float> all{{"p0", 0}, {"p1", 1}, {"p2", 2}, {"p3", 3}, {"p4", 4}, {"p5", 5}};
    const auto without = [&](std::initializer_list<const char*> gone) {
        std::map<std::string, float> out = all;
        for (const char* path : gone) {
            out.erase(path);
        }
        return out;
    };

    SECTION("nothing did") { CHECK(read(set, record) == all); }
    SECTION("others joined at the end") {
        number(set, "new", 9);
        CHECK(read(set, record) == all);
    }
    SECTION("the first went") {
        set.remove("p0");
        CHECK(read(set, record) == without({"p0"}));
    }
    SECTION("one in the middle went and others joined") {
        set.remove("p3");
        number(set, "new", 9);
        CHECK(read(set, record) == without({"p3"}));
    }
    SECTION("the last went and another joined in its place") {
        set.remove("p5");
        number(set, "new", 9);
        CHECK(read(set, record) == without({"p5"}));
    }
    SECTION("one was registered again under its path, now last") {
        set.remove("p2");
        number(set, "p2", 7);
        CHECK(read(set, record) == all);
    }
    SECTION("all were registered again, the other way round") {
        set.clear();
        for (int i = 5; i >= 0; --i) {
            number(set, "p" + std::to_string(i), 50.0f + static_cast<float>(i));
        }
        CHECK(read(set, record) == all);
    }
}

TEST_CASE("The recorded values are back for as long as they are asked for, and the new ones after", "[params][adr3244]") {
    params::ParameterSet set;
    number(set, "moved", 1);
    number(set, "still", 2);
    params::Parameter<glm::vec3>& place = set.add<glm::vec3>({.path = "place", .hardMin = glm::vec3(-9.0f), .hardMax = glm::vec3(9.0f)});
    const params::BaseRecord record(set);
    set.find("moved")->setBaseComponent(0, 5.0f);
    place.setBase({0.0f, 4.0f, 0.0f});
    number(set, "new", 3).setBase(8.0f);
    {
        const params::RecordedBases then(set, record);
        CHECK(then.anyMoved());
        CHECK(set.find("moved")->baseComponent(0) == 1.0f);
        CHECK(place.base() == glm::vec3(0.0f));
        CHECK(set.find("new")->baseComponent(0) == 8.0f);
    }
    CHECK(set.find("moved")->baseComponent(0) == 5.0f);
    CHECK(place.base() == glm::vec3(0.0f, 4.0f, 0.0f));
    CHECK_FALSE(params::RecordedBases(set, params::BaseRecord(set)).anyMoved());
}
