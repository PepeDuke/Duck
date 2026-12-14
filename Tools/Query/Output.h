#pragma once
// Printing hits: grep-like text for people, JSON for scripts and agents.
#include "Search.h"
#include <ostream>

namespace duckq {
struct OutputOptions {
    bool json = false;
    bool count = false; // Only how many.
    int context = 0;    // Lines around a one-line hit.
};
void print(std::ostream &out, const std::vector<Hit> &hits, const Index &index, const OutputOptions &options);
// A JSON string literal, quotes included.
std::string jsonString(const std::string &text);
} // namespace duckq
