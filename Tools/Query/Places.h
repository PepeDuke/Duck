#pragma once
// Places in source files, written path.dk, path.dk:line or path.dk:from-to:
// reading code by position, where a query finds it by shape.
#include "Search.h"
#include <optional>

namespace duckq {
struct Place {
    enum class Kind : std::uint8_t {
        File,  // path.dk: an outline of it.
        Line,  // path.dk:316: the function around the line.
        Range, // path.dk:660-1110, or 660,1110 as sed writes it, or 660- to the end.
    };
    Kind kind = Kind::File;
    std::string written;
    fs::path path;
    int line = 0, endLine = 0;

    // Nothing when the word is not a place. A column after the line, as rg and
    // compilers print it, is ignored. Throws std::runtime_error for a range
    // that runs backwards.
    static std::optional<Place> parse(const std::string &word, const fs::path &workingFolder);
    // Every word as a place; empty unless all of them are.
    static std::vector<Place> parseAll(const std::vector<std::string> &words, const fs::path &workingFolder);
};
// The project the file belongs to, or the file alone when it has none.
Selection selectionFor(const Place &place);
// Where the place's file is in the index; index.files.size() when it is not there.
size_t fileOf(const Place &place, const Index &index);

// The code to show for a place. `context` lines around a Line, instead of its
// function, when not 0. Throws std::runtime_error when the file has no such line.
std::vector<Hit> show(const Place &place, size_t file, Index &index, int context);
// The lines a place covers, for `in`: of a Line, the function around it.
Range rangeOf(const Place &place, size_t file, Index &index);
// For reading results instead of listing them: replaces each one-line hit
// inside a function by that function, once, with the hit lines marked. A short
// function shows whole, a long one its head and `context` lines around each
// mark (0 for the default). All together stay within a screenful an agent can
// take in: what no longer fits shows only its first marks. A hit outside every
// function stays as it is. Returns how many functions were cut that short.
size_t read(std::vector<Hit> &hits, Index &index, int context);
} // namespace duckq
