#pragma once
// Reading results instead of listing them (-r): the code around every match,
// in one answer that is never longer than a reader can take in at once.
#include "Search.h"

namespace duckq {
struct ReadOptions {
    int context = 0;   // Lines around each match, always; 0 to show as much as there is room for.
    bool full = false; // No limit: every function whole.
};
// Code asked for by its place: some lines, or a whole file when there are none.
struct ReadPlace {
    size_t file;
    std::vector<Hit> lines; // As show() gives them.
};
// What was shown of the hits read() was given.
struct ReadSummary {
    size_t matches = 0;
    size_t functions = 0, others = 0; // Others are stretches between functions, and containers.
    size_t partly = 0;                // Functions and containers with lines left out.
    size_t named = 0;                 // Those with only their heading.
    size_t dropped = 0;               // Not even that: counted only.
    bool crowded = false;             // Lines asked for by number took most of the room.
    std::vector<Hit> places;          // All of them, in order, also those left out.
    // Files asked for that did not fit: how far they are shown, and the functions after that.
    struct Cut { size_t file; int shown, lines; std::vector<Hit> functions; };
    std::vector<Cut> cut;
};
// Gathers the one-line hits inside a function into that function, with the hit
// lines marked, then decides how much of each to show. All start with a
// heading and grow one level at a time, in order, while there is room: the
// first matches, some lines around each, more lines, the whole function. So
// one result shows whole, and hundreds shrink evenly.
//
// `asked` comes before them, with the matches inside it marked there. Its lines
// always show. A file shows from its first line as far as there is room next to
// the first matches, ending between two functions.
ReadSummary read(std::vector<Hit> &hits, const std::vector<ReadPlace> &asked, Index &index, const ReadOptions &options);
} // namespace duckq
