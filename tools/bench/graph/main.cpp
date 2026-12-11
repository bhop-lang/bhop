#include <cstdint>
#include <iostream>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

using Id = std::uint64_t;
struct Node { Id value; std::unordered_set<Id> outgoing, incoming; };
using Graph = std::unordered_map<Id, Node>;

void connect(Graph& g, Id a, Id b) {
    if (g.at(a).outgoing.insert(b).second) g.at(b).incoming.insert(a);
}

void remove_node(Graph& g, Id id) {
    auto entry = g.extract(id);
    for (Id b : entry.mapped().outgoing) if (b != id) g.at(b).incoming.erase(id);
    for (Id a : entry.mapped().incoming) if (a != id) g.at(a).outgoing.erase(id);
}

Id checksum(const Graph& g) {
    Id sum = 0;
    for (const auto& [id, node] : g) {
        sum += node.value;
        for (Id b : node.outgoing) sum += node.value * g.at(b).value;
    }
    return sum;
}

int main(int argc, char** argv) {
    if (argc > 1 && std::string_view(argv[1]) == "hub") {
        constexpr int leaves = 8192;
        Graph g;
        for (int i = 1; i <= leaves + 1; ++i) g[i].value = i;
        for (int i = 0; i < leaves; ++i) connect(g, 1, i + 2);
        auto built = checksum(g);
        for (int i = 0; i < leaves; ++i) remove_node(g, 2 + (i * 4051) % leaves);
        std::cout << built << " " << checksum(g) << "\n";
        return 0;
    }
    constexpr int n = 49152;
    Graph g;
    std::vector<Id> ids(n);
    for (int i = 0; i < n; ++i) { ids[i] = i + 1; g[ids[i]].value = ids[i]; }
    for (int i = 0; i < n; ++i)
        for (int step : {1, 17, 257}) connect(g, ids[i], ids[(i + step) % n]);
    for (int i = 0; i < n; i += 3) remove_node(g, ids[i]);
    auto partial = checksum(g);
    for (int i = 0; i < n; i += 3) { ids[i] += n; g[ids[i]].value = ids[i]; }
    for (int i = 0; i < n; ++i) {
        for (int step : {1, 17, 257}) {
            int j = (i + step) % n;
            if (i % 3 == 0 || j % 3 == 0) connect(g, ids[i], ids[j]);
        }
    }
    std::cout << partial << " " << checksum(g) << "\n";
}
