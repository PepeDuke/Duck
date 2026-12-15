#pragma once
// Running a query against the index: what it finds, as a list of hits.
#include "Query.h"

namespace duckq {
const char *kindWord(HitKind kind);

struct Hit {
    HitKind kind;
    size_t file;
    int line, column;
    int firstLine, endLine; // The code to show, for a hit that shows code; firstLine == endLine == line otherwise.
    bool code = false;      // Show firstLine..endLine instead of the one line.
    std::string name;       // The qualified name of a declaration, or empty.
    std::string note{};       // More for its heading, or empty.
    struct Mark { int line, column; };
    std::vector<Mark> marked{}; // Places in its code to point at, one per line, in order.
    // When only some of its code is to be printed: these parts, in order,
    // perhaps none. An outline's parts are members, with no mark for the gaps.
    bool partial = false, outline = false;
    struct Part { int line, endLine; };
    std::vector<Part> parts{};
    bool asked = false; // Asked for by its place, so its long lines are never cut.
};
struct SearchOptions {
    bool ignoreCase = false;
    bool everyFile = false; // Look into files that cannot match too, to check the filters.
    const std::vector<Range> *scope = nullptr; // Only hits inside these lines, when set.
    const std::vector<Range> *excluded = nullptr; // No hits inside these, when set.
};
struct Found {
    std::vector<Hit> hits; // In file and line order, without duplicates.
    // Files that could have held a match but do not parse, so only their
    // names, text and comments were searched.
    std::vector<size_t> unparsed;
    size_t candidates = 0; // Files looked into.
    // Calls left out only because they have no receiver and the query asks for
    // one with `_.`: they may call a method of their own container, or a free function.
    size_t withoutReceiver = 0;
};
// Loads what the query needs of the files that could match, and searches them.
Found search(const Query &query, Index &index, const SearchOptions &options);
// A path as someone wrote it, from a folder. Takes /c/Epic as Git Bash writes it.
fs::path writtenPath(const std::string &written, const fs::path &workingFolder);
// The files a name without all of its folders means: Frame.dk, or Vulkan/Frame.dk.
// Searched ones, or else those of referenced projects.
std::vector<size_t> filesNamed(const std::string &written, const Index &index);
// Adds what another query found, each place once, in file and line order.
void merge(Found &into, Found more);
// Drops hits that the options' scopes leave out.
void keepScope(std::vector<Hit> &hits, const SearchOptions &options);
// The lines `in <scope>` names: a module, a container, or a function written with ().
// Throws std::runtime_error when nothing has that name.
std::vector<Range> scopeRanges(const std::string &scope, const fs::path &workingFolder, Index &index);
// The lines `in -` names, from text another program wrote: duckq's own results,
// or lines that start with path.dk or path.dk:line, as rg, git and compilers
// write. A declaration printed with its code covers all of that code, another
// line only itself, and a path alone the whole file. `unknown` counts the named
// .dk files that are not searched.
std::vector<Range> pipedRanges(const std::string &text, const fs::path &workingFolder, const Index &index, size_t &unknown);

enum class ListKind : std::uint8_t { Containers, Functions, Enums, Statics, Tests };
std::vector<Hit> list(ListKind kind, Index &index);
} // namespace duckq
