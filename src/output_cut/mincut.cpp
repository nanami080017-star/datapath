#include <boost/graph/adjacency_list.hpp>
#include <boost/graph/push_relabel_max_flow.hpp>

#include <cstdint>
#include <iostream>
#include <vector>

using Traits = boost::adjacency_list_traits<boost::vecS, boost::vecS, boost::directedS>;
using Graph = boost::adjacency_list<boost::vecS, boost::vecS, boost::directedS, boost::no_property,
    boost::property<boost::edge_capacity_t, int64_t,
    boost::property<boost::edge_residual_capacity_t, int64_t,
    boost::property<boost::edge_reverse_t, Traits::edge_descriptor>>>>;

int main()
{
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);
    size_t nodes, arcs;
    if (!(std::cin >> nodes >> arcs))
        return 1;

    Graph graph(nodes);
    auto capacity = get(boost::edge_capacity, graph);
    auto residual = get(boost::edge_residual_capacity, graph);
    auto reverse = get(boost::edge_reverse, graph);
    for (size_t i = 0; i < arcs; ++i) {
        size_t from, to;
        int64_t weight;
        if (!(std::cin >> from >> to >> weight))
            return 1;
        auto forward = add_edge(from, to, graph).first;
        auto backward = add_edge(to, from, graph).first;
        capacity[forward] = weight;
        capacity[backward] = 0;
        reverse[forward] = backward;
        reverse[backward] = forward;
    }
    constexpr size_t source = 0, sink = 1;
    std::cout << boost::push_relabel_max_flow(graph, source, sink) << '\n';

    // A residual path from s forces a vertex onto the source side in
    // every minimum cut. A residual path to t forces the sink side.
    std::vector<char> side(nodes, '.');
    auto mark = [&](size_t root, char label, bool backwards) {
        std::vector<size_t> todo{root};
        side[root] = label;
        for (size_t i = 0; i < todo.size(); ++i) {
            auto edges = out_edges(todo[i], graph);
            for (auto e = edges.first; e != edges.second; ++e) {
                auto next = target(*e, graph);
                if (side[next] == '.' && residual[backwards ? reverse[*e] : *e] > 0) {
                    side[next] = label;
                    todo.push_back(next);
                }
            }
        }
    };
    mark(source, 'A', false);
    mark(sink, 'B', true);
    for (auto node : side)
        std::cout << node;
    std::cout << '\n';
}
