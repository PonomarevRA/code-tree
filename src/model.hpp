#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace ct {
using Id = uint32_t;
struct File { std::string path, text; };
struct Site { Id line, column; std::string name, reason; };
// Declaration coordinates are one-based, columns count UTF-16 units.
struct Node {
    std::string file;
    Id line, column;
    std::string name, kind, signature, provider;
    std::vector<Site> unresolved{};
};
struct Edge { Id source, target; Site site; };
struct Graph {
    std::vector<Node> nodes;
    std::vector<Edge> edges;
    Id python_errors = 0, cs_errors = 0;
};
// Append declarations and resolved project calls. Keep uncertain sites on their caller.
void python(const std::vector<File>& files, Graph& graph);
void csharp(const std::vector<File>& files, Graph& graph, const std::vector<std::string>& defines);
}
