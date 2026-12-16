#pragma once
// What every name in a checked module refers to, and how it is used there:
// the compiler's own answers, read off its analysis afterwards.
#include "Pipeline.h"
#include <cstdint>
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
// All of it is one block of memory, the same in a file, so reading one back
// takes no work for each link.
struct ModuleLinks {
    Row<std::uint32_t> files;  // Paths, for text().
    Row<Symbol> symbols;       // Those declared here, and the ones used here.
    Row<Link> links;           // By file, line and column.
    Row<std::uint32_t> failed; // Functions with errors: what follows the first in each is unknown.

    std::string_view text(std::uint32_t at) const { return texts + at; }
    std::string_view bytes() const { return block; }
    bool known() const { return !block.empty(); } // False when the module could not be checked at all.
    // Of a block that bytes() gave, kept alive by its owner. False when it is damaged.
    bool view(std::shared_ptr<const void> owner, std::string_view bytes);

private:
    std::shared_ptr<const void> memory;
    std::string_view block;
    const char *texts = "";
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
