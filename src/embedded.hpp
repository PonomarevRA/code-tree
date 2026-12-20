#pragma once
#include "facts.hpp"
#include "extra_lexer.hpp"
#include "preprocess.hpp"
#include "wire.hpp"
#include <unordered_map>

namespace ct::embedded {
using Text=std::string_view;
constexpr Id module=UINT32_MAX;
enum class Board { none,arduino,pico,esp,stm32 };
struct Body { Id id; size_t first,end; bool free_zero; };
struct Point { Id line,column; };
std::string sketch_scope(Text path);
inline bool sketch(Text path) { return path.ends_with(".ino") || path.ends_with(".pde"); }
Board detect(Text path,const std::vector<Include>& includes);
void firmware(const File& file,Facts& facts,Board board,const std::vector<extra::Token>& tokens,
              const std::vector<Body>& bodies);
void devices(const File& file,Facts& facts);
Facts pio(const File& file);
void net_keys(const File& file,Facts& facts);
void bind(const Facts& facts,Id base,Graph& graph);

// Only file-local observations are available. Two boards in the same
// repository must not acquire shared pins just because their numbers match.
class Evidence {
    const File& file;
    Facts& facts;
    Writer data;
    std::unordered_map<std::string,Id> resources;
    std::unordered_map<std::string,Id> handlers;
    size_t budget=16u<<20;
public:
    Evidence(const File& file,Facts& facts);
    void link(Id source,Id target,Point site,Text api,Text relation);
    void callback(Id source,Point site,Text api,Text name);
    Id resource(Point at,Text family,Text kind,Text name);
    void finish() { facts.hardware+=data.data; }
};
}
