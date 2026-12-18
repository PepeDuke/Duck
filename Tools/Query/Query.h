#pragma once
// A query as the user wrote it, sorted into what it asks for. A query is Duck
// code with holes: `_` is any one name, type or expression, `...` is any
// number of arguments, parameters or statements, and `*` inside a name is a
// wildcard. Its shape says what it finds, as Duck's own rules do: a name is a
// container, a name with () is a function, code with arguments is a use.
#include "Index.h"
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace duckq {
enum class QueryKind : std::uint8_t {
    Container,  // Player, Player #{, Tier #@: code of every fragment.
    Outline,    // Player.: its members.
    Function,   // Spawn(), Player.Update(): code of each overload.
    Declaration,// int _(Item&, ...), Item* _: declarations of that shape; may also carry a code pattern.
    Code,       // _ :: Item(), Spawn(...): statements and expressions of that shape.
    Text,       // "hello": string literals.
    Literal,    // -F: anywhere on a line.
    Comment,    // // TODO: comments.
};
// Names the compiler never produces, standing in for holes while a pattern parses.
inline const char *const AnyType = "DuckQueryAny";
inline const char *const AnyName = "DuckQueryName";
inline const char *const RestHole = "DuckQueryRest";
inline const char *const WildcardMark = "DuckQueryStar"; // A `*` inside a name, until the query is lexed.
inline const char *const PatternFunction = "DuckQueryPattern";
inline const char *const PatternRecord = "DuckQueryRecord";

struct SignaturePattern {
    std::string name;        // As written, maybe dotted or with wildcards; "_" for any.
    bool anyResult = false;  // No result type was written, or it was `_`.
    duck::Type result;
    struct Parameter {
        bool rest = false; // `...`
        bool any = false;  // `_`
        duck::Type type;
        bool reference = false;
    };
    std::vector<Parameter> parameters;
};
struct FieldPattern {
    std::string name;      // "_" for any.
    duck::Type type;
    std::shared_ptr<duck::Expr> initializer; // Null when the pattern has none.
    bool owning = false;   // Written with :: or ().
};
struct Query {
    QueryKind kind = QueryKind::Code;
    std::string written; // The query as typed.
    std::string name;    // Container or function name, for Container, Outline and Function.
    std::optional<BlockKind> block; // Player #{: only that kind of block.
    bool enumOnly = false;          // Tier #@
    std::string text;               // Text and Comment.
    std::optional<SignaturePattern> signature;
    std::optional<FieldPattern> field;
    // A code pattern: the statements of the synthetic function it parsed into.
    // One expression statement is searched as an expression, so it is also
    // found inside larger expressions.
    duck::Program program;
    const duck::Stmts *statements = nullptr;
    const duck::Expr *expression = nullptr;
    // What a file needs for the query to match in it: it must pass one of
    // these. Empty for queries answered without looking into code.
    std::vector<Filter> filters;
    std::string parseError; // Why the code pattern did not parse, if it did not.

    // Throws std::runtime_error for a query that cannot be understood.
    static Query parse(const std::string &written, const Index &index);
};
// A readable dump of a pattern's syntax tree, for --explain.
std::string explain(const Query &query);
} // namespace duckq
