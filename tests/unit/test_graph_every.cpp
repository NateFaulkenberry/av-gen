// Every graph of up to five nodes, checked against an answer worked out another way. A graph is its set of links, so the
// walk below -- from no links, through every connect, disconnect and removal there is -- meets every graph that any
// sequence of those calls can make, of any length. What it does not say: more than five nodes, or several pins a node.

#include "graph/graph.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_set>

using namespace avgen::graph;

namespace {

constexpr std::size_t kNodes = 5;
using Links = std::uint32_t; // bit from * kNodes + to

const std::array<std::string, kNodes> kName{"a", "b", "c", "d", "e"};

Links bit(std::size_t from, std::size_t to) {
    return Links{1} << (from * kNodes + to);
}

Graph make(Links links, const std::string& type) {
    Graph g;
    for (const std::string& name : kName) {
        Node n;
        n.name = name;
        n.type = type;
        g.nodes.push_back(n);
    }
    for (std::size_t i = 0; i < kNodes; ++i) {
        for (std::size_t j = 0; j < kNodes; ++j) {
            if ((links & bit(i, j)) != 0) {
                g.links.push_back({kName[i], "out", kName[j], "in"});
            }
        }
    }
    return g;
}

// The links of a graph, and whether any is there twice.
Links linksOf(const Graph& g, bool& twice) {
    Links links = 0;
    for (const Link& l : g.links) {
        const Links b = bit(static_cast<std::size_t>(l.fromNode[0] - 'a'), static_cast<std::size_t>(l.toNode[0] - 'a'));
        twice = twice || (links & b) != 0;
        links |= b;
    }
    return links;
}

using Reach = std::array<std::array<bool, kNodes>, kNodes>;

Reach reachable(Links links) {
    Reach r{};
    for (std::size_t i = 0; i < kNodes; ++i) {
        for (std::size_t j = 0; j < kNodes; ++j) {
            r[i][j] = (links & bit(i, j)) != 0;
        }
    }
    for (std::size_t k = 0; k < kNodes; ++k) {
        for (std::size_t i = 0; i < kNodes; ++i) {
            for (std::size_t j = 0; j < kNodes; ++j) {
                r[i][j] = r[i][j] || (r[i][k] && r[k][j]);
            }
        }
    }
    return r;
}

std::string text(Links links) {
    std::string s;
    for (std::size_t i = 0; i < kNodes; ++i) {
        for (std::size_t j = 0; j < kNodes; ++j) {
            s += (links & bit(i, j)) != 0 ? kName[i] + ">" + kName[j] + " " : "";
        }
    }
    return s;
}

} // namespace

TEST_CASE("Every graph of five nodes stays a graph with no circle", "[graph][every]") {
    const bool many = GENERATE(true, false); // an input that takes many links, and one that takes one
    NodeTypeInfo type;
    type.type = many ? "test/every-many" : "test/every-one";
    type.label = many ? "Takes many links" : "Takes one link"; // the registry keeps it, and its own test reads all of it
    type.description = "For the search of every graph (test only).";
    PinInfo in;
    in.name = "in";
    in.multi = many;
    PinInfo out;
    out.name = "out";
    type.inputs = {in};
    type.outputs = {out};
    NodeRegistry::instance().add(type, {});

    std::unordered_set<Links> seen{0};
    std::deque<Links> todo{0};
    std::size_t faults = 0;
    std::string first;
    const auto wrong = [&](const std::string& what, Links links, const std::string& then) {
        if (faults++ == 0) {
            first = what + ": " + text(links) + "then " + then;
        }
    };
    const auto visit = [&](Links links) {
        if (seen.insert(links).second) {
            todo.push_back(links);
        }
    };
    while (!todo.empty()) {
        const Links links = todo.front();
        todo.pop_front();
        const Reach reach = reachable(links);

        const Graph here = make(links, type.type);
        const auto order = here.topologicalOrder();
        if (order.size() != kNodes) {
            wrong("no order", links, "nothing");
        }
        for (const Link& l : here.links) {
            std::size_t from = kNodes;
            std::size_t to = 0;
            for (std::size_t i = 0; i < order.size(); ++i) {
                from = order[i]->name == l.fromNode ? i : from;
                to = order[i]->name == l.toNode ? i : to;
            }
            if (from >= to) {
                wrong("a link goes backward in the order", links, "nothing");
            }
        }
        bool twice = false;
        for (std::size_t j = 0; j < kNodes; ++j) {
            Links into = 0;
            for (std::size_t i = 0; i < kNodes; ++i) {
                into |= bit(i, j);
            }
            for (std::size_t i = 0; i < kNodes; ++i) {
                Graph g = make(links, type.type);
                const bool taken = g.connect(kName[i], "out", kName[j], "in").has_value();
                const bool circle = i == j || reach[j][i];
                const Links want = circle ? links : ((many ? links : links & ~into) | bit(i, j));
                const Links got = linksOf(g, twice);
                if (taken == circle || got != want || twice) {
                    wrong(taken == circle ? "the wrong answer" : "the wrong links", links, kName[i] + ">" + kName[j]);
                }
                visit(got);
            }
            Graph g = make(links, type.type);
            g.disconnect(kName[j], "in");
            if (linksOf(g, twice) != (links & ~into)) {
                wrong("the wrong links", links, "disconnect " + kName[j]);
            }
            visit(links & ~into);
            Graph h = make(links, type.type);
            h.removeNode(kName[j]);
            for (const Link& l : h.links) {
                if (l.fromNode == kName[j] || l.toNode == kName[j]) {
                    wrong("a link to nothing", links, "remove " + kName[j]);
                }
            }
        }
    }
    INFO(first);
    CHECK(faults == 0);
    CHECK(seen.size() == (many ? 29281u : 1296u)); // the known numbers of acyclic graphs, and of forests, on five named nodes
}
