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
    int column = 0; // Of a Line, when written: the questions about names use it.

    // Nothing when the word is not a place. The code to
    // show does not depend on a column, which rg and compilers print after the line. Throws std::runtime_error for a range
    // that runs backwards.
    static std::optional<Place> parse(const std::string &word, const fs::path &workingFolder);
    // Every word as a place; empty unless all of them are.
    static std::vector<Place> parseAll(const std::vector<std::string> &words, const fs::path &workingFolder);
};
// Finds the files of places written without all of their folders. A name that
// several files have means all of them, unless the place is a line in one:
// then, and when no file has the name, throws std::runtime_error.
std::vector<Place> located(const std::vector<Place> &places, const Index &index);
// The project the file belongs to, or the file alone when it has none.
Selection selectionFor(const Place &place);
// Where the place's file is in the index; index.files.size() when it is not there.
size_t fileOf(const Place &place, const Index &index);

// The code to show for a place. `context` lines around a Line, instead of its
// function, when not 0. Throws std::runtime_error when the file has no such line.
std::vector<Hit> show(const Place &place, size_t file, Index &index, int context);
// The lines a place covers, for `in`: of a Line, the function around it.
Range rangeOf(const Place &place, size_t file, Index &index);
// The innermost function, method, property or test that holds a line, its
// leading comments included; null when none does. Needs the file's declarations.
const DeclarationFact *functionAt(const Facts &facts, int line);
// What is between the functions around a line that is in none: members, or the
// declarations of a file. Functions and stretches together make up a file.
Hit stretch(int line, size_t file, Index &index);
// A function as a hit that shows its code.
Hit whole(const DeclarationFact &d, size_t file, const Facts &facts);
} // namespace duckq
