#pragma once
// What one command asks for, from its words:
//   <query> [or <query>]... [in <scope>...] [not in <scope>...]
//   list <kind> [in ...]
//   check [in ...]
//   uses|callers|calls|what|members <name or place> [or <name>]... [as <kind>...] [in ...]
//   <place>...
// Places can also stand where a query does: <place>... or <query> [in ...]
#include "Links.h"
#include "Places.h"

namespace duckq {
// What connects names, which the compiler's links answer.
enum class Relation : std::uint8_t { None, Uses, Callers, Calls, What, Members };
const char *relationWord(Relation relation);

struct Request {
    std::vector<std::string> queries;          // As written; any may match. "-" for the piped one.
    std::vector<std::string> scopes, excluded; // After `in` and `not in`. "-" for what is piped in.
    std::vector<Place> places;                 // Files and lines to show, whatever the scopes.
    std::string list;                          // What `list` lists, when it is that.
    bool check = false;                        // `check`: report errors.
    Relation relation = Relation::None;        // What `queries` are asked for; they are names or places then.
    LinkKinds kinds = 0;                       // After `as`; 0 for all.

    // `or`, `in` and `not in` count only as words of their own, so quoted code
    // is never read as them. Throws std::runtime_error for a mistake.
    static Request parse(const std::vector<std::string> &words, const fs::path &workingFolder, bool fixed = false);
    // Whether it takes a query or a scope from standard input. Only then is it
    // read: a script may leave it open without writing.
    bool readsInput() const;
    // The project it is about: the one given with -p, or that of the first
    // place when nothing is searched, or that of the working folder.
    Selection selection(const LoadOptions &load, const fs::path &workingFolder) const;
};
// The lines a list of scopes names. `unknown` counts piped files that are not searched.
std::vector<Range> resolveScopes(const std::vector<std::string> &scopes, const std::string &input, const fs::path &workingFolder,
                                 Index &index, size_t &unknown);
} // namespace duckq
