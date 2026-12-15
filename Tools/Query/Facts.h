#pragma once
// What duckq knows about one source file without parsing it again: the names
// it uses, its declarations, its text literals and its comments. Facts answer
// most queries by themselves and say which files the others must parse.
//
// They are one block of plain records, laid out the same in memory and in an
// index file (see Store.h), so loading them is a read and no decoding. duckc
// writes them too, while it builds.
#include "Pipeline.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <string_view>

namespace duckq {
// Identifies the compiler front end and these records: a hash of their
// sources. Facts written by any other build are never read.
std::uint64_t frontendId();

std::uint64_t hashText(std::string_view text);

enum class HitKind : std::uint8_t {
    Container, Enum, Block, Function, Method, Constructor, Destructor, Property, Indexer, Markup, Test,
    Field, Static, Code, Text, Comment, Use,
    Lines, // A range of lines asked for by number.
};

// ---- Records. Every member is four bytes, so a block has no padding. ----
struct Span {
    std::uint32_t at = 0, size = 0; // In the block's text pool.
};
struct FragmentFact {
    Span name;
    std::uint32_t isEnum;
    std::int32_t line, endLine;
    std::int32_t firstLine; // line, moved up over the comments just above it.
    std::uint32_t firstBlock, blockCount;
};
struct BlockFact {
    std::uint32_t kind; // duck::BlockKind
    std::int32_t line, endLine;
};
struct DeclarationFact {
    Span name;                 // Qualified, as in Player.Update.
    std::uint32_t container;   // How many bytes of name are its container, 0 for none.
    std::uint32_t kind;        // HitKind
    std::int32_t line, column; // Of its name.
    std::int32_t endLine, firstLine;
};
// The code of one #if or #else, from its '{' to its '}'.
struct BranchFact {
    Span condition;      // "#if MCP"
    std::uint32_t state; // duck::Branch::State, with the flags the facts were made with.
    std::int32_t line, column, endLine, endColumn;
};
struct TextFact {
    Span text;
    std::int32_t line, column;
};
template <class T> struct Slice {
    const T *first = nullptr;
    std::uint32_t count = 0;
    const T *begin() const { return first; }
    const T *end() const { return first + count; }
    size_t size() const { return count; }
    const T &operator[](size_t i) const { return first[i]; }
};

// Where a version of a file is told apart from the next one.
struct FileKey {
    std::uint64_t size = 0;
    std::int64_t time = 0; // Last write; 0 for a file that is missing.
    bool operator==(const FileKey &o) const { return size == o.size && time == o.time; }
    bool operator!=(const FileKey &o) const { return !(*this == o); }
};
FileKey fileKey(const std::string &path); // UTF-8.

enum FactFlags : std::uint32_t {
    LexFailed = 1,      // Only the comments before the error are known.
    DefinesMacros = 2,
    Parsed = 4,         // Declarations and kinds are known, or ParseFailed is set.
    ParseFailed = 8,
    ParsedPartly = 16,  // Some #if branches parse and others do not.
};

// What other files contribute to how a file parses: the container names and
// macros of the whole project, by the last segment of their names.
class Environment {
public:
    Environment() = default;
    Environment(const std::set<std::string> &containerNames, const duck::MacroTable &macros);
    // The part of it a file can see. Parsed facts hold while this stays the
    // same, so a new container only invalidates files that mention its name.
    std::uint64_t seenBy(Slice<std::uint64_t> nameHashes) const;
    bool macro(std::uint64_t nameHash) const;
    bool hasMacros() const { return !macros.empty(); }

private:
    struct Entry { std::uint64_t name, value; };
    std::vector<Entry> table; // Open addressing; a name of 0 is free.
    std::vector<std::uint64_t> macros; // Sorted.
    void add(std::uint64_t name, std::uint64_t value);
};

// A read-only view of one file's block.
class Facts {
public:
    Facts() = default;
    explicit operator bool() const { return head != nullptr; }

    FileKey key() const { return {head->size, head->time}; }
    std::uint32_t flags() const { return head->flags; }
    bool has(FactFlags flag) const { return (head->flags & flag) != 0; }
    std::uint64_t environment() const { return head->environment; } // What it was parsed under.
    std::uint64_t statementKinds() const { return head->statements; } // Bits by StmtKind.
    std::uint64_t expressionKinds() const { return head->expressions; } // Bits by ExprKind.
    std::string_view error() const { return text(head->error); }
    std::string_view text(Span s) const { return {pool + s.at, s.size}; }

    Slice<std::uint64_t> nameHashes; // Every word of the file, sorted.
    Slice<Span> names;               // The same words, in no useful order.
    Slice<Span> containerNames;      // As duck::collectContainerNames gives them.
    Slice<FragmentFact> fragments;
    Slice<BlockFact> blocks;
    Slice<TextFact> literals, comments;
    Slice<DeclarationFact> declarations;
    Slice<BranchFact> branches; // An outer one before those inside it.

    // The outermost branch around a place that is not surely compiled, or null.
    const BranchFact *branchAt(int line, int column) const;

    // The whole block, for writing it out.
    std::string_view bytes() const { return {reinterpret_cast<const char *>(head), head ? size_t(head->bytes) : 0}; }

    // A block read from an index file. `owner` keeps its memory alive. Empty
    // when the bytes are not a whole, undamaged block.
    static Facts view(std::shared_ptr<const void> owner, const char *data, size_t available);

    struct Head {
        std::uint64_t check;  // hashText of everything after it.
        std::uint64_t bytes;  // Of the block, a multiple of 8.
        std::uint64_t size;
        std::int64_t time;
        std::uint64_t environment, statements, expressions;
        std::uint32_t flags;
        Span error;
        std::uint32_t nameCount, containerNameCount, fragmentCount, blockCount, literalCount, commentCount, declarationCount;
        std::uint32_t poolSize;
        std::uint32_t branchCount;
    };

private:
    friend class FactsBuilder;
    std::shared_ptr<const void> owner;
    const Head *head = nullptr;
    const char *pool = nullptr;
};

// Makes a file's facts: first from its tokens, then completed by a parse.
// They cover the code of every #if branch: what is in several is kept once.
// `tokens`, `comments` and `branches` are as the tolerant front end gives them.
Facts lexicalFacts(const FileKey &key, const std::string &text, const std::vector<duck::Token> &tokens,
                   const std::vector<duck::Comment> &comments, const duck::Branches &branches, const std::string &error);
// `units` are those that parse, of the tokens and of branches.others. `error`
// is why one does not.
Facts parsedFacts(const Facts &lexical, const std::string &text, const std::vector<const duck::Program *> &units, const std::string &error,
                  std::uint64_t environment);
// Whether a source may have an #if or a #define. duckc drops the branches it
// does not compile, so it makes no facts for such a file.
bool mayBranch(std::string_view text);

// ---- The syntax tree ----
// Where a token was written: a token copied from a macro body is reported at
// the outermost call, since that is the code the user wrote there.
const duck::Token &written(const duck::Token &t);
// Whether a function was written by the user, not made by the compiler.
bool userFunction(const duck::Function &f);
// What a parsed function is, from its key: Player.$Update is a method,
// Player.$$new$int a constructor, World.Spawn a static function.
struct FunctionInfo {
    HitKind kind = HitKind::Function;
    std::string container, member;
    std::string display() const { return container.empty() ? member : container + "." + member; }
};
FunctionInfo describe(const duck::Function &f);
// Whether a token is a name or keyword rather than punctuation or a literal.
bool word(const duck::Token &t);

// Visits every statement and expression of a parsed file.
struct Walk {
    std::function<void(const duck::Stmts &)> onList;
    std::function<void(const duck::Stmt &)> onStmt;
    std::function<void(const duck::Expr &)> onExpr;
    void unit(const duck::Program &unit);
    void list(const duck::Stmts &statements);
    void stmt(const duck::Stmt &s);
    void expr(const duck::Expr &e);
};
} // namespace duckq
