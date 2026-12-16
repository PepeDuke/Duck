#pragma once
// What every name in a checked module refers to, and how it is used there:
// the compiler's own answers, read off its analysis afterwards.
#include "Pipeline.h"
#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace duckq {
// How a name is used. The word is what `as` takes and what results show; the
// other one reads from the used side. A place can be used in several ways at
// once, as `x += 1` reads and writes x, so each is a bit.
#define DUCKQ_LINK_KINDS(X)                                                                        \
    X(Call, "call", "called by")                                                                   \
    X(Read, "read", "read by")                                                                     \
    X(Write, "write", "written by")                                                                \
    X(Move, "move", "moved away by")                                                               \
    X(Alias, "alias", "aliased by")                                                                \
    X(Reference, "reference", "passed by reference by")                                            \
    X(Value, "value", "used as a value by")                                                        \
    X(Construct, "construct", "constructed by")                                                    \
    X(Type, "type", "named as a type by")                                                          \
    X(Field, "field", "type of")                                                                   \
    X(Parameter, "parameter", "type of a parameter of")                                            \
    X(Result, "result", "result of")                                                               \
    X(Local, "local", "type of a local in")                                                        \
    X(Cast, "cast", "cast to by")                                                                  \
    X(Parent, "parent", "parent of")                                                               \
    X(Override, "override", "overridden by")                                                       \
    X(Attribute, "attribute", "attribute of")                                                      \
    X(Markup, "markup", "tag in")                                                                  \
    X(Using, "using", "imported by")                                                               \
    X(Path, "path", "named in a path by")                                                          \
    X(Declare, "declaration", "declared in") /* Of a container's blocks and a property's accessors. */
enum class LinkKind : std::uint32_t {
#define DUCKQ_LINK_ENUM(name, word, inverse) name,
    DUCKQ_LINK_KINDS(DUCKQ_LINK_ENUM)
#undef DUCKQ_LINK_ENUM
    Count
};
using LinkKinds = std::uint32_t; // Bits by LinkKind.
constexpr LinkKinds bit(LinkKind kind) { return LinkKinds(1) << unsigned(kind); }
// Of a call, as this.Parent.Update(): it runs that one, never an override.
constexpr LinkKinds DirectCall = LinkKinds(1) << 31;
const char *word(LinkKind kind);
std::string words(LinkKinds kinds); // "read, write"

enum class SymbolKind : std::uint32_t {
    Builtin, // Of the language itself. Symbol 0 of every module, and not one thing.
    Container, Enum, EnumMember, Field, Static, Property, Function, Method, Constructor, Destructor, Indexer, Test, Macro,
    Parameter, Local,
    AnyMethod, // What `e..Name()` calls: some method of that name, found at run time.
    Script,    // A file's statements.
};
const char *word(SymbolKind kind);
// Whether it is one a name in other functions can mean.
inline bool shared(SymbolKind kind) { return kind != SymbolKind::Builtin && kind != SymbolKind::Parameter && kind != SymbolKind::Local; }

// The part of a name after its last dot.
inline std::string_view lastPart(std::string_view name) { return name.substr(name.rfind('.') + 1); }

struct EarlierLinks;
constexpr std::uint32_t NoFile = UINT32_MAX;
// Something with a name. The same one, seen from several modules or builds,
// has the same kind and key, and is declared in the same file.
struct Symbol {
    SymbolKind kind = SymbolKind::Builtin;
    std::uint32_t file = NoFile; // In ModuleLinks::files; where it is declared.
    std::int32_t line = 0, column = 0;
    // For ModuleLinks::text.
    std::uint32_t key = 0;    // The compiler's name for it, which tells constructors apart. Of a local, its own place.
    std::uint32_t name = 0;   // As people write it: Player.Update.
    std::uint32_t detail = 0; // Its type or signature.
};
struct Link {
    std::uint32_t from, to; // In ModuleLinks::symbols. `from` is the declaration it is in, 0 for none.
    std::uint32_t file;
    std::int32_t line, column;
    LinkKinds kinds;
};
template <typename T> struct Row {
    const T *first = nullptr;
    size_t count = 0;
    const T *begin() const { return first; }
    const T *end() const { return first + count; }
    size_t size() const { return count; }
    const T &operator[](size_t i) const { return first[i]; }
};
// Where a block that is read piece by piece comes from. `read` fills memory
// from an offset in the block, or returns false.
constexpr size_t LinkPage = 16 * 1024;
std::vector<std::uint64_t> pageChecks(std::string_view block); // A hash of each page.
struct LinkSource {
    size_t size = 0;
    std::vector<std::uint64_t> checks;
    std::function<bool(size_t offset, char *into, size_t size)> read;
};
// The links of one module. All of it is one block, the same in memory and in a
// file. One read from a file may have only some pages in memory: whatever is
// asked for here brings in the pages it is on, from any thread.
class ModuleLinks {
public:
    bool known() const { return state != nullptr; } // False when the module could not be checked at all.
    size_t fileCount() const { return files.size(); }
    std::string_view path(size_t file) const { return paths + files[file]; }
    const Row<std::uint32_t> &failures() const { return failed; } // Functions with errors: what follows the first in each is unknown.

    size_t symbolCount() const { return symbols.size(); } // Those declared here, and the ones used here.
    const Symbol &symbol(size_t i) const { return one(symbols, i); }
    std::string_view text(std::uint32_t at) const;
    // The symbols with this last part in their name, and maybe a few more, in
    // order. A constructor is also under its container's name, as it is
    // written so, and ~Player under Player.
    std::vector<std::uint32_t> called(std::string_view last) const;
    // Those right inside a container, and maybe a few more, in order.
    std::vector<std::uint32_t> inside(std::string_view container) const;
    std::vector<std::uint32_t> onLine(std::uint32_t file, int line) const; // Those declared there, in order.

    // Links, by file, line and column; of those to a symbol, its
    // declarations come first.
    template <class Each> void linksTo(std::uint32_t symbol, Each each) const {
        if (symbol >= symbols.size()) return;
        const auto first = one(toStart, symbol), last = std::min(one(toStart, symbol + size_t(1)), std::uint32_t(toLinks.size()));
        for (auto i = first; i < last; ++i) each(link(one(toLinks, i)));
    }
    template <class Each> void declarations(std::uint32_t symbol, Each each) const {
        for (auto i = one(toStart, symbol); i < std::min(one(toStart, symbol + size_t(1)), std::uint32_t(toLinks.size())); ++i) {
            const auto &found = link(one(toLinks, i));
            if (!(found.kinds & bit(LinkKind::Declare))) return;
            each(found);
        }
    }
    template <class Each> void linksFrom(std::uint32_t symbol, Each each) const {
        for (auto i = firstRun(symbol); i < runs.size() && one(runs, i).from == symbol; ++i)
            for (std::uint32_t k = 0; k < one(runs, i).count; ++k) each(link(one(runs, i).first + k));
    }
    template <class Each> void linksOnLine(std::uint32_t file, int line, Each each) const {
        for (auto i = firstLink(file, line, 0); i < links.size() && link(i).file == file && link(i).line == line; ++i) each(link(i));
    }
    bool linked(std::uint32_t file, int line, int column) const;

    // Everything, for what reads it all anyway.
    Row<Symbol> allSymbols() const { return load(symbols.begin(), symbols.end()), load(texts, end), symbols; }
    Row<Link> allLinks() const { return load(links.begin(), links.end()), links; }
    std::string_view bytes() const { return known() ? (load(begin, end), std::string_view(begin, size_t(end - begin))) : std::string_view(); }

    // Of a whole block in memory, kept alive by its owner.
    bool view(std::shared_ptr<const void> owner, std::string_view bytes);
    // Of a block elsewhere. False when its start is damaged; later damage
    // reads as zeros and shows in damaged().
    bool open(LinkSource source);
    bool damaged() const;

private:
    struct Run { std::uint32_t from, first, count; }; // Links in a row from the same symbol, by that.
    struct Name { std::uint32_t hash, symbol; };      // By hash.
    struct State;
    friend ModuleLinks collectLinks(const duck::Program &, const duck::Program &, const duck::CheckedModule &, const duck::MacroTable &, const EarlierLinks &);

    std::shared_ptr<State> state;
    const char *begin = nullptr, *end = nullptr, *paths = "", *texts = "";
    Row<std::uint32_t> files, failed, places, toStart, toLinks; // places: the symbols declared in a file, by where.
    Row<Symbol> symbols;
    Row<Name> names;
    Row<Run> runs;
    Row<Link> links;

    void load(const void *from, const void *to) const;
    template <typename T> const T &one(const Row<T> &row, size_t i) const { return load(row.first + i, row.first + i + 1), row[i]; }
    const Link &link(size_t i) const { return one(links, i < links.size() ? i : 0); }
    std::vector<std::uint32_t> hashed(std::uint32_t hash) const;
    size_t firstRun(std::uint32_t from) const;
    size_t firstLink(std::uint32_t file, int line, int column) const;
    bool divide(const char *memory, size_t size);
};
// What an earlier check of the same module found, when every declaration in it
// still means the same: the links in its settled files are taken over, and
// only the other files' code is read.
struct EarlierLinks {
    const ModuleLinks *links = nullptr;
    std::set<duck::SourceId> settled;
};
ModuleLinks collectLinks(const duck::Program &program, const duck::Program &imports, const duck::CheckedModule &checked, const duck::MacroTable &macros,
                         const EarlierLinks &earlier = {});
} // namespace duckq
