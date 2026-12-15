#pragma once
// Printing hits: grep-like text for people, JSON for scripts and agents.
#include "Search.h"
#include <ostream>

namespace duckq {
struct OutputOptions {
    bool json = false;
    bool count = false; // Only how many.
    int context = 0;    // Lines around a one-line hit.
    // Long lines are cut around the match: in one-line results, and in code too.
    bool cutLines = true, cutCode = false;
};
void print(std::ostream &out, const std::vector<Hit> &hits, Index &index, const OutputOptions &options);
// How many characters a hit prints as, or anything over `enough` once it is that long.
size_t printedSize(const Hit &hit, Index &index, const OutputOptions &options, size_t enough);
// A JSON string literal, quotes included.
std::string jsonString(const std::string &text);
} // namespace duckq
