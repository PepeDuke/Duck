#pragma once
// The project duckq searches: every source file with its facts, and the text,
// tokens and syntax tree of those a query needs. Facts come from the index
// file when they still hold; the rest is read, lexed and, only for files that
// could match, parsed.
#include "Frontend.h"
#include "Plan.h"
#include "Store.h"
#include <chrono>
#include <iosfwd>
#include <limits>

namespace duckq {
const char *blockOpener(duck::BlockKind kind); // "{", "#{", "@{", "={", "T{", "#@{"
using duck::BlockKind;

// A span of lines, for scoping a search.
struct Range {
    size_t file;
    int line, endLine;
};
constexpr int LastLine = std::numeric_limits<int>::max();

// What a file must contain for a query to match anything in it. It may let
// through a file with no match, never hold back one that has some.
struct Filter {
    struct Word {
        std::string text;
        bool whole; // A whole word of the file, or just part of one.
    };
    std::vector<Word> words; // All of them.
    // For each entry, at least one statement or expression of these kinds.
    struct Kinds { std::uint64_t statements = 0, expressions = 0; };
    std::vector<Kinds> kinds;

    // The words of a name as written in a query: dots, `~` and other marks
    // separate words, `*` cuts one into parts, and only the last segment of a
    // dotted path counts, since source may leave the others out.
    void name(const std::string &written);
};

struct SourceFile {
    std::string path;    // Canonical, UTF-8.
    std::string display; // As printed: relative to the working folder when inside it.
    std::string module;
    bool searched = true; // False for a file read only for its declarations (a referenced project).
    Facts facts;
    // Loaded when a query needs them. The first is the file as it compiles; a
    // file with #if has more, with other branches taken. Code outside them is in all.
    std::vector<duck::Program> units;              // Those that parse.
    std::vector<std::vector<duck::Token>> tokens;  // The last has the words of #if and #define.

private:
    friend class Index;
    FileKey key;
    std::string defines;        // PlannedFile::defines, which the facts and tokens were made with.
    bool changed = false;       // The facts are not in the index file.
    std::string collectError;   // Its names or macros clash with another file's.
    enum class Held : std::uint8_t { Unknown, Yes, No } held = Held::Unknown; // Whether parsed facts still hold.
    std::uint64_t unitEnvironment = 0;
    size_t loaded = SIZE_MAX;   // Its place in Index::loader while its tokens are there.
    bool hasText = false;
    std::string text;
    std::vector<size_t> lineStarts; // Line N starts at lineStarts[N - 1].
};

class Index {
public:
    std::vector<SourceFile> files;
    std::vector<std::string> modules; // Those searched.
    std::set<std::string> containerNames;
    duck::MacroTable macros;
    std::ostream *timings = nullptr; // Where phase() reports to.

    // Reads nothing yet.
    Index(Selection selection, bool cache);
    // Brings the plan and the facts up to date with the files on disk. Throws
    // std::runtime_error when the project cannot be read.
    void refresh();
    // Sets what a query searches and how paths are printed.
    void view(bool references, const fs::path &workingFolder);

    // Whether a file could match, from its facts alone.
    bool mayMatch(size_t file, const Filter &filter, bool ignoreCase = false);
    // Loads what a search reads of these files. A file that fails to lex or
    // parse keeps the error in its facts instead.
    enum class Level : std::uint8_t { Declarations, Tree, Tokens };
    void need(const std::vector<size_t> &wanted, Level level);

    int lineCount(size_t file);
    std::string lineText(size_t file, int line);

    // What to write to the index file, or nothing when it is up to date. The
    // copy is safe to write on another thread while this index is used.
    std::unique_ptr<Store> unsaved();
    fs::path indexFile() const { return selection.indexFile(); }
    const Plan &project() const { return plan; } // Its files are at the same places as `files`.
    FileKey key(size_t file) const { return files[file].key; }
    bool cached() const { return cache; }
    // Frees syntax trees, tokens and texts when they hold more than a small project's
    // worth, for an index that stays in memory.
    void trim();

    void phase(const char *name);

private:
    Selection selection;
    bool cache;
    std::chrono::steady_clock::time_point last = std::chrono::steady_clock::now();
    Plan plan;
    bool started = false, planChanged = false;
    Environment environment;
    std::unique_ptr<duck::Frontend> loader; // Holds the tokens of files lexed by refresh().
    size_t lexedFiles = 0, parsedFiles = 0;

    bool parsedFactsHold(SourceFile &file) const;
    void loadText(SourceFile &file);
    void setText(SourceFile &file, std::string text);
    // Lexes files into `batch`, one input each, making facts for those without.
    std::unique_ptr<duck::Frontend> lex(const std::vector<size_t> &batch);
    void borrowBuildFacts(std::unordered_map<std::string, size_t> missing);
};
// A name must start as names do to pass the parser, so in a parsed pattern
// `*Client` is spelled `_**Client`. wildcard() and Filter::name() read both.
inline const char *const LeadingWildcard = "_**";
// Glob match with `*` for any run of characters; exact otherwise.
bool wildcard(const std::string &pattern, const std::string &text);
// Whether `name` matches a written name: the whole qualified name, or its
// last segments (`Inner` and `Game.Inner` both match Game.Inner).
bool nameMatches(const std::string &written, const std::string &qualified);
} // namespace duckq
