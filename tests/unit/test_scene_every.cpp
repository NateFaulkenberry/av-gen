// Every way to hang up to five nodes of a scene under one another, parents that do not exist included, checked against an
// answer worked out another way. The walk from the empty scene through every add, parent and remove meets every
// arrangement that any sequence of those calls can make. What it does not say: six nodes or more, or what is drawn.

#include "assets/asset_registry.hpp"
#include "core/log.hpp"
#include "scene/composition.hpp"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstddef>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace avgen;

namespace {

constexpr std::size_t kNodes = 5;
using Parents = std::map<std::string, std::string>; // node -> parent, "" at the top

bool hasCircle(const Parents& parents) {
    for (const auto& [name, parent] : parents) {
        std::string at = parent;
        for (std::size_t i = 0; i <= parents.size(); ++i) {
            if (at == name) {
                return true;
            }
            const auto it = parents.find(at);
            if (it == parents.end()) {
                break;
            }
            at = it->second;
        }
    }
    return false;
}

std::string text(const Parents& parents) {
    std::string s;
    for (const auto& [name, parent] : parents) {
        s += name + "<" + parent + " ";
    }
    return s;
}

scene::CompositionNode orb(const std::string& name, const std::string& parent) {
    scene::CompositionNode node;
    node.kind = scene::NodeKind::Orb;
    node.name = name;
    node.parent = parent;
    return node;
}

// A parent that is not there is a warning each time, and there are some tens of thousands here.
struct Quiet {
    spdlog::level::level_enum was = spdlog::default_logger()->level();
    Quiet() { spdlog::default_logger()->set_level(spdlog::level::off); }
    ~Quiet() { spdlog::default_logger()->set_level(was); }
    Quiet(const Quiet&) = delete;
    Quiet& operator=(const Quiet&) = delete;
};

} // namespace

TEST_CASE("Every arrangement of five scene nodes stays a tree", "[scene][composition][every]") {
    const std::array<std::string, kNodes> names{"a", "b", "c", "d", "e"};
    const Quiet quiet;
    assets::AssetRegistry registry;
    std::set<Parents> seen{{}};
    std::deque<Parents> todo{{}};
    std::size_t faults = 0;
    std::string first;
    const auto wrong = [&](const std::string& what, const Parents& from, const std::string& then) {
        if (faults++ == 0) {
            first = what + ": " + text(from) + "then " + then;
        }
    };
    const auto build = [&](const Parents& parents) {
        auto c = std::make_unique<scene::Composition>(registry);
        for (const auto& [name, parent] : parents) {
            if (!c->addNode(orb(name, ""))) {
                wrong("a node was refused", parents, "add " + name);
            }
        }
        for (const auto& [name, parent] : parents) {
            if (!parent.empty() && !c->setParent(name, parent)) {
                wrong("an arrangement met before was refused", parents, name + "<" + parent);
            }
        }
        return c;
    };
    const auto read = [](const scene::Composition& c) {
        Parents parents;
        for (const auto& node : c.nodes()) {
            parents.emplace(node->name, node->parent);
        }
        return parents;
    };
    const auto check = [&](const scene::Composition& c, const Parents& want, const Parents& from, const std::string& then) {
        const Parents got = read(c);
        if (got != want || c.nodes().size() != want.size()) {
            wrong("the wrong arrangement", from, then);
        } else if (seen.insert(got).second) {
            todo.push_back(got);
        }
    };
    while (!todo.empty()) {
        const Parents here = todo.front();
        todo.pop_front();
        for (const std::string& name : names) {
            for (std::size_t p = 0; p <= kNodes; ++p) {
                const std::string parent = p < kNodes ? names[p] : "";
                const std::string then = name + "<" + parent;
                auto c = build(here);
                const bool taken = here.contains(name) ? c->setParent(name, parent).has_value()
                                                       : c->addNode(orb(name, parent)).has_value();
                Parents want = here;
                want[name] = parent;
                const bool circle = hasCircle(want);
                if (taken == circle) {
                    wrong("the wrong answer", here, then);
                }
                check(*c, circle ? here : want, here, then);
            }
        }
        for (const auto& [gone, parent] : here) {
            auto c = build(here);
            if (!c->removeNode(gone)) {
                wrong("a node would not go", here, "remove " + gone);
            }
            Parents want = here;
            want.erase(gone);
            for (auto& [name, under] : want) {
                under = under == gone ? parent : under; // a child is handed to its grandparent
            }
            check(*c, want, here, "remove " + gone);
        }
    }
    INFO(first);
    CHECK(faults == 0);
    CHECK(seen.size() == 4802);
}
