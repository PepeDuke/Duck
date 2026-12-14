#pragma once
// Running a query against the index: what it finds, as a list of hits.
#include "Query.h"

namespace duckq {
enum class HitKind : std::uint8_t {
    Container, Enum, Block, Function, Method, Constructor, Destructor, Property, Indexer, Markup, Test,
    Field, Static, Code, Text, Comment, Use,
};
const char *kindWord(HitKind kind);

struct Hit {
    HitKind kind;
    size_t file;
    int line, column;
    int firstLine, endLine; // The code to show, for a hit that shows code; firstLine == endLine == line otherwise.
    bool code = false;      // Show firstLine..endLine instead of the one line.
    std::string name;       // The qualified name of a declaration, or empty.
};
struct SearchOptions {
    bool ignoreCase = false;
    const std::vector<Range> *scope = nullptr; // Only hits inside these lines, when set.
};
// The hits of a query, in file and line order, without duplicates.
std::vector<Hit> search(const Query &query, const Index &index, const SearchOptions &options);
// The lines `in <scope>` names: a module, a container, or a function written with ().
// Throws std::runtime_error when nothing has that name.
std::vector<Range> scopeRanges(const std::string &scope, const Index &index);

enum class ListKind : std::uint8_t { Containers, Functions, Enums, Statics, Tests };
std::vector<Hit> list(ListKind kind, const Index &index);
} // namespace duckq
