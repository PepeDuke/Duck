#pragma once
// The parsed view of a project that duckq searches: every source file with its
// text, tokens and parsed declarations, and the container fragments found in
// its tokens.
#include "Pipeline.h"
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace duckq {
namespace fs = std::filesystem;

// One brace block of a container declaration. `Player { } #{ } T{ }` is one
// fragment with three blocks.
enum class BlockKind : std::uint8_t { Instance, Static, Getter, Setter, Test, Enum };
const char *blockOpener(BlockKind kind); // "{", "#{", "@{", "={", "T{", "#@{"

struct Block {
    BlockKind kind;
    int line, endLine;
};
enum class FragmentKind : std::uint8_t { Container, Enum };
// One declaration of a container or enum. The same name can have several,
// in one file or many: they merge.
struct Fragment {
    FragmentKind kind;
    std::string name;      // Qualified, as in Game.Inner.
    size_t file;           // Index into Index::files.
    int line, endLine;     // The header line through the last block's closing brace.
    int firstLine;         // line, moved up over the comments just above it.
    std::vector<Block> blocks;
};
// A span of lines, for scoping a search.
struct Range {
    size_t file;
    int line, endLine;
};
struct SourceFile {
    fs::path path;
    std::string display; // The path as printed: relative to the working folder when inside it.
    std::string module;
    bool searched = true; // False for a file loaded only for its declarations (a referenced project).
    std::string text;
    std::vector<size_t> lineStarts; // Offset of each line in text; line N starts at lineStarts[N - 1].
    std::vector<duck::Token> tokens; // After preprocessing; empty when lexing failed.
    bool parsed = false;
    std::string error; // Why lexing or parsing failed, or empty.
    duck::Program unit;
    // The comments of the file: where each starts and its text without the markers.
    struct Comment {
        int line, column;
        std::string text;
    };
    std::vector<Comment> comments;

    std::string lineText(int line) const;
    int lineCount() const { return int(lineStarts.size()); }
};
// What to load, from -p and --refs.
struct LoadOptions {
    fs::path project; // A .dkp, a folder or a .dk file; empty to look from the working folder.
    bool references = false;
};
struct Index {
    std::vector<SourceFile> files;
    std::vector<Fragment> fragments;
    std::vector<std::string> modules;
    std::set<std::string> containerNames;
    duck::MacroTable macros;
    fs::path origin; // The project file or folder loaded.

    // Fails with std::runtime_error when the project cannot be read.
    static Index load(const LoadOptions &options);
};
// The first line of the `//` comments just above `line`, or `line` when none.
int leadingComments(const SourceFile &file, int line);
// Whether a token is a name or keyword rather than punctuation or a literal.
bool word(const duck::Token &t);
// Glob match with `*` for any run of characters; exact otherwise.
bool wildcard(const std::string &pattern, const std::string &text);
// Whether `name` matches a written name: the whole qualified name, or its
// last segments (`Inner` and `Game.Inner` both match Game.Inner).
bool nameMatches(const std::string &written, const std::string &qualified);
} // namespace duckq
