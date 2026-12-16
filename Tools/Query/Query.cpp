#include "Query.h"
#include <algorithm>
#include <cctype>
#include <sstream>
#include <stdexcept>

namespace duckq {
using duck::Tok;
using duck::Token;

namespace {
std::string trim(const std::string &s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

// `...` stands for any arguments, parameters or statements when it fills a
// whole slot: right after `(`, `,` or `{` (or at the start) and right before
// `)`, `,` or `}` (or at the end). Elsewhere, as in 0...9, it is a range.
std::string replaceRestHoles(const std::string &text) {
    std::string out;
    for (size_t i = 0; i < text.size();) {
        if (text.compare(i, 3, "...") == 0) {
            size_t before = out.find_last_not_of(" \t\r\n");
            size_t after = text.find_first_not_of(" \t\r\n", i + 3);
            const bool opens = before == std::string::npos || std::string("(,{\n").find(out[before]) != std::string::npos;
            const bool closes = after == std::string::npos || std::string("),}").find(text[after]) != std::string::npos;
            if (opens && closes) {
                out += RestHole;
                i += 3;
                continue;
            }
        }
        out += text[i++];
    }
    return out;
}

// Marks each `*` that is a wildcard inside a name, as in `On*(...)` and
// `_.*Count = _`, so it is not read as a multiplication or a pointer. It must
// touch the name: `a * b` multiplies, and `Item* x` and `Item*)` are types.
std::string markWildcards(const std::string &text) {
    auto letter = [](char c) { return std::isalpha(static_cast<unsigned char>(c)) || c == '_'; };
    auto part = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '*'; };
    std::string out;
    for (size_t i = 0; i < text.size();) {
        if (text[i] == '"' || text[i] == '\'') { // Literals stay as they are.
            const size_t start = i;
            for (++i; i < text.size() && text[i] != text[start]; ++i)
                if (text[i] == '\\') ++i;
            i = std::min(i + 1, text.size());
            out.append(text, start, i - start);
            continue;
        }
        if (!part(text[i])) {
            out += text[i++];
            continue;
        }
        const size_t start = i;
        while (i < text.size() && part(text[i])) ++i;
        const auto run = text.substr(start, i - start);
        const size_t next = text.find_first_not_of(" \t", i);
        const char after = next == std::string::npos ? '\n' : text[next];
        const bool touching = next == i, member = start && text[start - 1] == '.';
        // `_.Room*` has no container whose type it could be.
        const bool anyReceiver = start >= 2 && text.compare(start - 2, 2, "_.") == 0 && (start == 2 || !part(text[start - 3]));

        const auto first = run.find_first_not_of('*'), last = run.find_last_not_of('*');
        bool name = first != std::string::npos && run.find('*') != std::string::npos && letter(run[first]);
        bool onlyHoles = true; // `_*_` multiplies.
        for (size_t k = 0; k < run.size() && name; ++k) {
            onlyHoles = onlyHoles && (run[k] == '*' || run[k] == '_');
            if (run[k] == '*' && k + 1 < run.size() && std::isdigit(static_cast<unsigned char>(run[k + 1]))) name = false; // x*2
        }
        name = name && !onlyHoles;
        // A star before the name is a wildcard where a name starts or after a dot.
        if (name && first > 0 && !member && !(touching && after == '(')) name = false;
        // One after it must be followed by what cannot follow a type or a factor.
        if (name && last + 1 < run.size()) {
            const bool assigns = next != std::string::npos && next + 1 < text.size() && text[next + 1] == '=' &&
                                 std::string("+-*/%&|^!<>").find(after) != std::string::npos;
            name = (touching && (after == '(' || (after == '.' && text.compare(next, 3, "...") != 0))) || after == '\n' ||
                   after == '=' || after == ':' || assigns ||
                   (anyReceiver && !letter(after) && after != '[' && !(touching && after == '&'));
        }
        for (const char c : run) {
            if (c == '*' && name) out += WildcardMark;
            else out += c;
        }
    }
    return out;
}
// The name with its wildcards as the user wrote them.
std::string unmarked(std::string name) {
    for (size_t at; (at = name.find(WildcardMark)) != std::string::npos;) name.replace(at, std::char_traits<char>::length(WildcardMark), "*");
    return name;
}

// A segment that is a hole is any name: `_.Update` is every container's Update.
std::string openSegments(std::string name) {
    for (size_t start = 0; start < name.size();) {
        const auto end = std::min(name.find('.', start), name.size());
        if (end - start == 1 && name[start] == '_') name[start] = '*';
        start = end + 1;
    }
    return name;
}

bool punct(const Token &t, Tok kind) { return !t.string && t.text == kind; }

bool statementWord(const Token &t) {
    switch (t.text.kind()) {
    case Tok::Return: case Tok::If: case Tok::Else: case Tok::For: case Tok::While: case Tok::Do:
    case Tok::Switch: case Tok::Case: case Tok::Default: case Tok::Break: case Tok::Continue:
    case Tok::Using: case Tok::This: case Tok::Null: case Tok::True: case Tok::False:
        return true;
    default:
        return t.text == std::string(RestHole);
    }
}
// A token that can be part of a written type: a word, or * & [ ] - and the
// comma of `string, int pair`.
bool typeToken(const Token &t) {
    if (word(t)) return !statementWord(t);
    return punct(t, Tok::Star) || punct(t, Tok::Ampersand) || punct(t, Tok::LeftBracket) ||
           punct(t, Tok::RightBracket) || punct(t, Tok::Minus) || punct(t, Tok::Comma);
}
bool hole(const Token &t) { return word(t) && t.text == std::string("_"); }

// Offsets of the pattern's tokens in its text, so a pattern can be rewritten
// by slicing the text instead of re-spelling tokens.
struct Source {
    std::string text;
    std::vector<size_t> lineStarts{0};
    explicit Source(std::string s) : text(std::move(s)) {
        for (size_t i = 0; i < text.size(); ++i)
            if (text[i] == '\n') lineStarts.push_back(i + 1);
    }
    size_t offset(const Token &t) const { return lineStarts[size_t(t.line - 1)] + size_t(t.column - 1); }
    // The token's extent in the text; a string token's text has no quotes.
    size_t end(const Token &t) const {
        size_t k = offset(t);
        if (t.string) {
            const char quote = text[k];
            for (++k; k < text.size() && text[k] != quote; ++k)
                if (text[k] == '\\') ++k;
            return k + 1;
        }
        return k + t.text.size();
    }
    std::string slice(const Token &from, const Token &to) const { return text.substr(offset(from), end(to) - offset(from)); }
};

struct Edit {
    size_t at, length;
    std::string with;
};
std::string applyEdits(std::string text, std::vector<Edit> edits) {
    std::sort(edits.begin(), edits.end(), [](const Edit &a, const Edit &b) { return a.at > b.at; });
    for (const auto &e : edits) text.replace(e.at, e.length, e.with);
    return text;
}

duck::Program parseText(const std::string &text, const Index &index) {
    auto names = index.containerNames;
    names.insert(AnyType);
    names.insert(PatternRecord);
    auto tokens = duck::preprocess(duck::lex(text, 0));
    for (auto &t : tokens)
        if (!t.string && t.text.str().find(WildcardMark) != std::string::npos) {
            auto name = unmarked(t.text.str());
            if (name[0] == '*') name.insert(0, "_*");
            t.text = duck::TokenText::intern(name);
        }
    return duck::parse(std::move(tokens), names, index.macros);
}

// The index just past the bracket that closes the one at `open`.
size_t closing(const std::vector<Token> &tokens, size_t open) {
    int depth = 0;
    for (size_t k = open; k < tokens.size(); ++k) {
        if (tokens[k].string) continue;
        if (punct(tokens[k], Tok::LeftParen) || punct(tokens[k], Tok::LeftBracket) || punct(tokens[k], Tok::LeftBrace)) ++depth;
        else if ((punct(tokens[k], Tok::RightParen) || punct(tokens[k], Tok::RightBracket) || punct(tokens[k], Tok::RightBrace)) &&
                 --depth == 0)
            return k;
    }
    return tokens.size();
}

// `int _(Item&, ...)`: a written type, a name, and a parameter list that ends
// the pattern. Without the type, as Duck leaves out void, types as parameters
// tell `Spawn(Item&, int)` from a call. `problem` is set when only some are types.
std::optional<SignaturePattern> signaturePattern(const std::vector<Token> &tokens, const Source &source, const Index &index, std::string &problem) {
    size_t open = 0;
    while (open < tokens.size() && !punct(tokens[open], Tok::LeftParen)) {
        if (punct(tokens[open], Tok::LeftBrace) || punct(tokens[open], Tok::Assign) ||
            punct(tokens[open], Tok::ColonColon) || punct(tokens[open], Tok::Colon))
            return std::nullopt;
        ++open;
    }
    if (open < 1 || open >= tokens.size() || closing(tokens, open) != tokens.size() - 1) return std::nullopt;
    // The name: a dotted path just before the parenthesis.
    size_t nameStart = open - 1;
    if (!word(tokens[nameStart])) return std::nullopt;
    while (nameStart >= 2 && punct(tokens[nameStart - 1], Tok::Dot) && word(tokens[nameStart - 2])) nameStart -= 2;
    if (!word(tokens[0]) || statementWord(tokens[nameStart])) return std::nullopt;
    for (size_t k = 0; k < nameStart; ++k)
        if (!typeToken(tokens[k])) return std::nullopt;

    SignaturePattern pattern;
    pattern.name = unmarked(source.slice(tokens[nameStart], tokens[open - 1]));
    if (pattern.name != "_") pattern.name = openSegments(pattern.name);
    const bool anyResult = !nameStart || (nameStart == 1 && hole(tokens[0]));
    pattern.anyResult = anyResult;
    std::string text = anyResult ? std::string("int") : source.slice(tokens[0], tokens[nameStart - 1]);
    for (size_t k = 0; k < nameStart && !anyResult; ++k)
        if (hole(tokens[k])) throw std::runtime_error("`_` stands for a whole type, as in `_ Name(...)`");
    text += std::string(" ") + AnyName + "(";

    // Parameters: split at top-level commas.
    std::vector<std::pair<size_t, size_t>> segments;
    const size_t close = tokens.size() - 1;
    size_t start = open + 1;
    int depth = 0;
    for (size_t k = open + 1; k <= close; ++k) {
        const auto &t = tokens[k];
        if (punct(t, Tok::LeftParen) || punct(t, Tok::LeftBracket)) ++depth;
        else if (punct(t, Tok::RightParen) || punct(t, Tok::RightBracket)) --depth;
        if ((k == close) || (depth == 0 && punct(t, Tok::Comma))) {
            if (k > start) segments.emplace_back(start, k);
            start = k + 1;
        }
    }
    size_t written = 0;
    std::vector<std::string> types;
    for (const auto &[from, to] : segments) {
        SignaturePattern::Parameter parameter;
        if (to - from == 1 && tokens[from].text == std::string(RestHole)) parameter.rest = true;
        else if (to - from == 1 && hole(tokens[from])) parameter.any = true;
        else {
            // A trailing name is dropped: only the type matters.
            size_t typeEnd = to;
            const auto &last = tokens[to - 1];
            if (to - from >= 2 && word(last)) {
                const auto &before = tokens[to - 2];
                if (word(before) || punct(before, Tok::Star) || punct(before, Tok::Ampersand) || punct(before, Tok::RightBracket))
                    typeEnd = to - 1;
            }
            for (size_t k = from; k < typeEnd; ++k)
                if (hole(tokens[k])) {
                    if (!nameStart) return std::nullopt; // Spawn(_ + 1)
                    throw std::runtime_error("`_` stands for a whole parameter type, as in `Name(_, int)`");
                }
            types.push_back(source.slice(tokens[from], tokens[typeEnd - 1]));
            text += (written ? ", " : "") + types.back() + " DuckQueryP" + std::to_string(written);
            ++written;
        }
        pattern.parameters.push_back(parameter);
    }
    text += ")\n{\n}\n";
    if (!nameStart && !written) return std::nullopt; // Spawn(...) and Spawn(_) are calls.

    // What does not parse as a declaration, such as `Player p(3)`, is code.
    duck::Program program;
    try {
        program = parseText(text, index);
    } catch (const std::exception &) {
        std::string wrong;
        for (const auto &type : types) try {
                parseText(std::string("int ") + AnyName + "(" + type + " DuckQueryP)\n{\n}\n", index);
            } catch (const std::exception &) {
                wrong += (wrong.empty() ? "`" : ", `") + unmarked(type) + "`";
            }
        if (const auto bad = size_t(std::count(wrong.begin(), wrong.end(), '`')) / 2; bad && bad < types.size())
            problem = wrong + (bad == 1 ? " is not a type" : " are not types") + " this project knows; write _ for any type";
        return std::nullopt;
    }
    if (program.empty()) return std::nullopt;
    const auto &function = program.front();
    pattern.result = function.result;
    size_t next = 0;
    for (auto &parameter : pattern.parameters) {
        if (parameter.rest || parameter.any) continue;
        if (next >= function.params.size()) return std::nullopt;
        parameter.type = function.params[next].type;
        parameter.reference = function.params[next].reference;
        ++next;
    }
    return pattern;
}

// `Item* _` or `Item* _ :: null`: a written type and a name, then maybe a default.
std::optional<FieldPattern> fieldPattern(const std::vector<Token> &tokens, const Source &source, const Index &index) {
    size_t split = 0;
    while (split < tokens.size() && !punct(tokens[split], Tok::Assign) && !punct(tokens[split], Tok::ColonColon)) {
        if (punct(tokens[split], Tok::LeftParen) || punct(tokens[split], Tok::Colon) || punct(tokens[split], Tok::LeftBrace))
            break;
        ++split;
    }
    // `Item* Part()`: an owning field built with its container.
    const bool built = split + 2 == tokens.size() && punct(tokens[split], Tok::LeftParen) && punct(tokens[split + 1], Tok::RightParen);
    if (split < tokens.size() && !built && !punct(tokens[split], Tok::Assign) && !punct(tokens[split], Tok::ColonColon))
        return std::nullopt;
    if (split < 2 || !word(tokens[split - 1]) || !word(tokens[0]) || hole(tokens[0])) return std::nullopt;
    for (size_t k = 0; k + 1 < split; ++k)
        if (!typeToken(tokens[k]) || hole(tokens[k])) return std::nullopt;
    if (split + 1 == tokens.size()) return std::nullopt; // `int x =` with nothing after.

    FieldPattern pattern;
    pattern.name = unmarked(tokens[split - 1].text.str());
    std::vector<Edit> edits{{source.offset(tokens[split - 1]), tokens[split - 1].text.size(), AnyName}};
    const auto body = applyEdits(source.text, edits);
    duck::Program program;
    try {
        program = parseText(std::string(PatternRecord) + "\n{\n" + body + "\n}\n", index);
    } catch (const std::exception &) {
        return std::nullopt;
    }
    for (auto &record : program.records) {
        if (record.name.text != std::string(PatternRecord)) continue;
        for (auto &field : record.fields) {
            if (field.name.text != std::string(AnyName)) continue;
            pattern.type = field.type;
            pattern.initializer = field.initializer;
            pattern.owning = field.type.role == duck::Type::Owner;
            return pattern;
        }
    }
    return std::nullopt;
}

// ---- What a file must contain to match a pattern ----
// Each of these adds only what the matcher in Search.cpp insists on.
void typeWords(const duck::Type &type, Filter &filter) {
    if ((type.base == duck::Type::Record || type.base == duck::Type::Enum) && type.record != AnyType) filter.name(type.record);
    if (type.element) typeWords(*type.element, filter);
    if (type.key) typeWords(*type.key, filter);
}
bool holeName(const std::string &name) { return name == "_" || name == RestHole || name == AnyName; }
void exprWords(const duck::Expr &e, Filter &filter) {
    using duck::ExprKind;
    switch (e.kind) {
    case ExprKind::Name: case ExprKind::Member: case ExprKind::DuckCall: case ExprKind::DuckCheck:
    case ExprKind::DuckExists: case ExprKind::TypeMember: case ExprKind::ScopeActive: case ExprKind::Call:
        if (!holeName(e.token.text.str())) filter.name(e.token.text.str());
        break;
    default:
        break;
    }
    if (e.castType != duck::Type::Void) typeWords(e.castType, filter);
    if (e.receiver) exprWords(*e.receiver, filter);
    for (const auto &arg : e.args) exprWords(*arg, filter);
}
void stmtWords(const duck::Stmt &s, Filter &filter) {
    if (!s.name.empty() && !holeName(s.name)) filter.name(s.name);
    if (!s.key.empty() && !holeName(s.key)) filter.name(s.key);
    if (s.type != duck::Type::Void) typeWords(s.type, filter);
    if (s.expr) exprWords(*s.expr, filter);
    if (s.target) exprWords(*s.target, filter);
    if (s.initializer) stmtWords(*s.initializer, filter);
    if (s.step) stmtWords(*s.step, filter);
    for (const auto &label : s.labels) exprWords(*label, filter);
    for (const auto &child : s.body) stmtWords(*child, filter);
    for (const auto &child : s.alternate) stmtWords(*child, filter);
}
std::uint64_t bit(duck::StmtKind kind) { return std::uint64_t(1) << unsigned(kind); }
std::uint64_t bit(duck::ExprKind kind) { return std::uint64_t(1) << unsigned(kind); }
void exprKinds(const duck::Expr &e, Filter &filter) {
    if (holeName(e.token.text.str()) && e.kind == duck::ExprKind::Name) return;
    Filter::Kinds kinds;
    kinds.expressions = bit(e.kind);
    if (e.kind == duck::ExprKind::Member) kinds.expressions |= bit(duck::ExprKind::Name); // `_.Rooms` finds a bare Rooms.
    if (e.kind == duck::ExprKind::Call && e.token.text.str().find('*') != std::string::npos)
        kinds.expressions |= bit(duck::ExprKind::Construct); // `Bo*(...)` finds Bolt(3).
    filter.kinds.push_back(kinds);
}
void stmtKinds(const duck::Stmt &s, Filter &filter) {
    using duck::StmtKind;
    if (s.kind == StmtKind::Expr) {
        if (s.expr) exprKinds(*s.expr, filter);
        return;
    }
    Filter::Kinds kinds;
    kinds.statements = bit(s.kind);
    if (s.kind == StmtKind::Own) kinds.statements |= bit(StmtKind::MoveInto);
    if (s.kind == StmtKind::Let) kinds.statements |= bit(StmtKind::Own);
    filter.kinds.push_back(kinds);
}
void addFilters(Query &query) {
    if (query.signature) {
        Filter filter;
        if (query.signature->name != "_") filter.name(query.signature->name);
        if (!query.signature->anyResult) typeWords(query.signature->result, filter);
        for (const auto &p : query.signature->parameters)
            if (!p.rest && !p.any) typeWords(p.type, filter);
        query.filters.push_back(std::move(filter));
    }
    if (query.field) {
        Filter filter;
        if (query.field->name != "_") filter.name(query.field->name);
        typeWords(query.field->type, filter);
        if (query.field->initializer) exprWords(*query.field->initializer, filter);
        query.filters.push_back(std::move(filter));
    }
    if (query.statements) {
        Filter filter;
        for (const auto &s : *query.statements) {
            stmtWords(*s, filter);
            stmtKinds(*s, filter);
        }
        query.filters.push_back(std::move(filter));
    }
}

void dump(std::ostream &out, const duck::Expr &e, int depth);
void dump(std::ostream &out, const duck::Stmt &s, int depth) {
    const std::string pad(size_t(depth) * 2, ' ');
    out << pad << "statement " << duck::kindName(s.kind);
    if (!s.name.empty()) out << " name=" << s.name;
    if (!s.key.empty()) out << " key=" << s.key;
    if (s.type != duck::Type::Void) out << " type=" << duck::typeName(s.type);
    if (s.reverse) out << " reverse";
    out << '\n';
    if (s.target) out << pad << " target:\n", dump(out, *s.target, depth + 1);
    if (s.expr) out << pad << " value:\n", dump(out, *s.expr, depth + 1);
    if (s.initializer) out << pad << " initializer:\n", dump(out, *s.initializer, depth + 1);
    if (s.step) out << pad << " step:\n", dump(out, *s.step, depth + 1);
    for (const auto &label : s.labels) dump(out, *label, depth + 1);
    if (!s.body.empty()) out << pad << " body:\n";
    for (const auto &child : s.body) dump(out, *child, depth + 1);
    if (!s.alternate.empty()) out << pad << " else:\n";
    for (const auto &child : s.alternate) dump(out, *child, depth + 1);
}
void dump(std::ostream &out, const duck::Expr &e, int depth) {
    const std::string pad(size_t(depth) * 2, ' ');
    out << pad << duck::kindName(e.kind);
    if (!e.token.text.empty()) out << " '" << e.token.text << "'";
    if (e.castType != duck::Type::Void) out << " type=" << duck::typeName(e.castType);
    out << '\n';
    if (e.receiver) out << pad << " receiver:\n", dump(out, *e.receiver, depth + 1);
    for (const auto &arg : e.args) dump(out, *arg, depth + 1);
}
// Whether a query is a dotted name, maybe with wildcards, and nothing after it
// but `.`, `()`, `#@` or a block opener such as `#{`; the suffix loses its spaces.
bool namedQuery(const std::string &written, std::string &name, std::string &suffix) {
    auto start = [](char c) { return std::isalpha(static_cast<unsigned char>(c)) || c == '_' || c == '*' || c == '~'; };
    auto part = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '*'; };
    size_t k = 0;
    for (;;) {
        if (k >= written.size() || !start(written[k])) return false;
        while (++k < written.size() && part(written[k])) {
        }
        if (k + 1 >= written.size() || written[k] != '.' || !start(written[k + 1])) break;
        ++k;
    }
    // `Player T{`: the T is the block's, not a second name.
    std::string rest;
    for (size_t i = k; i < written.size(); ++i)
        if (!std::isspace(static_cast<unsigned char>(written[i]))) rest += written[i];
    static const char *const suffixes[] = {"", ".", "()", "#@", "#@{", "#@{}", "{", "{}", "#{", "#{}", "@{", "@{}", "={", "={}", "T{", "T{}"};
    if (std::find(std::begin(suffixes), std::end(suffixes), rest) == std::end(suffixes)) return false;
    name = written.substr(0, k);
    suffix = rest;
    return true;
}
} // namespace

Query Query::parse(const std::string &typed, const Index &index) {
    Query query;
    query.written = typed;
    const auto written = trim(typed);
    if (written.empty()) throw std::runtime_error("empty query");

    if (written.compare(0, 2, "//") == 0) {
        query.kind = QueryKind::Comment;
        query.text = trim(written.substr(2));
        return query;
    }
    if (written.size() >= 2 && written.front() == '"' && written.back() == '"' &&
        written.find('"', 1) == written.size() - 1) {
        query.kind = QueryKind::Text;
        query.text = written.substr(1, written.size() - 2);
        return query;
    }

    // A bare name, with an optional suffix: `.`, `()`, `#@`, or a block opener.
    if (std::string suffix; namedQuery(written, query.name, suffix)) {
        const bool block = !suffix.empty() && suffix != "." && suffix[0] != '('; // `_ T{` is every test block.
        if (query.name == "_" && !block) throw std::runtime_error("`_` alone matches everything; give a name or a shape");
        query.name = openSegments(query.name);
        if (suffix.empty()) query.kind = QueryKind::Container;
        else if (suffix == ".") query.kind = QueryKind::Outline;
        else if (suffix[0] == '(') query.kind = QueryKind::Function;
        else if (suffix.compare(0, 2, "#@") == 0) query.kind = QueryKind::Container, query.enumOnly = true;
        else {
            query.kind = QueryKind::Container;
            switch (suffix[0]) {
            case '#': query.block = BlockKind::Static; break;
            case '@': query.block = BlockKind::Getter; break;
            case '=': query.block = BlockKind::Setter; break;
            case 'T': query.block = BlockKind::Test; break;
            default: query.block = BlockKind::Instance; break;
            }
        }
        return query;
    }

    const Source source(replaceRestHoles(markWildcards(written)));
    std::vector<Token> tokens;
    try {
        for (auto &t : duck::lex(source.text, 0))
            if (!punct(t, Tok::Newline) && !punct(t, Tok::Eof)) tokens.push_back(t);
    } catch (const std::exception &error) {
        throw std::runtime_error(std::string("cannot read the query: ") + error.what());
    }
    if (tokens.empty()) throw std::runtime_error("empty query");

    // A declaration shape is also tried as code: `Player _(...)` is both a
    // function returning a Player and a local Player built with arguments.
    std::string problem;
    query.signature = signaturePattern(tokens, source, index, problem);
    if (!query.signature) query.field = fieldPattern(tokens, source, index);

    // A code pattern: the statements of a synthetic function. A loop or if
    // written without a body gets an empty one, which matches any body.
    std::string body = source.text;
    const auto &first = tokens.front();
    if ((first.text == Tok::For || first.text == Tok::While || first.text == Tok::If) && !punct(tokens.back(), Tok::RightBrace))
        body += "\n{\n}";
    // Some statements are checked against the function's result as they
    // parse (`return ::x` needs a heap pointer result), so a pattern that
    // fails without one is tried again with one.
    for (const std::string &result : std::vector<std::string>{"", std::string(AnyType) + "* "}) {
        try {
            query.program = parseText(result + PatternFunction + "()\n{\n" + body + "\n}\n", index);
            for (const auto &function : query.program)
                if (function.name.text == std::string(PatternFunction)) query.statements = &function.body;
            query.parseError.clear();
            break;
        } catch (const std::exception &error) {
            if (query.parseError.empty()) query.parseError = error.what();
        }
    }
    if (query.statements && query.statements->empty()) query.statements = nullptr;
    if (query.statements && query.statements->size() == 1) {
        const auto &only = *query.statements->front();
        if (only.kind == duck::StmtKind::Expr && only.expr) query.expression = only.expr.get();
    }
    if (query.signature || query.field) {
        query.kind = QueryKind::Declaration;
        addFilters(query);
        return query;
    }
    if (!query.statements && !problem.empty()) throw std::runtime_error("cannot read the query: " + problem);
    if (!query.statements) {
        auto message = query.parseError;
        // Drop the synthetic location: it points into text the user never wrote.
        if (const auto at = message.find(": error: "); at != std::string::npos) message = message.substr(at + 9);
        throw std::runtime_error("cannot read the query as Duck code: " + (message.empty() ? std::string("no statement") : message));
    }
    query.kind = QueryKind::Code;
    addFilters(query);
    return query;
}

std::string explain(const Query &query) {
    std::ostringstream out;
    static const char *const kinds[] = {"container", "outline", "function", "declaration", "code", "text", "comment"};
    out << "query: " << query.written << "\nkind: " << kinds[size_t(query.kind)] << '\n';
    if (!query.name.empty()) out << "name: " << query.name << '\n';
    if (query.block) out << "block: " << blockOpener(*query.block) << '\n';
    if (query.enumOnly) out << "enum only\n";
    if (!query.text.empty()) out << "text: " << query.text << '\n';
    if (query.signature) {
        const auto &s = *query.signature;
        out << "signature: name=" << s.name << " result=" << (s.anyResult ? "_" : duck::typeName(s.result)) << " parameters:";
        for (const auto &p : s.parameters)
            out << ' ' << (p.rest ? "..." : p.any ? "_" : duck::typeName(p.type) + (p.reference ? "&" : ""));
        out << '\n';
    }
    if (query.field) {
        out << "field: name=" << query.field->name << " type=" << duck::typeName(query.field->type)
            << (query.field->owning ? " owning" : "") << '\n';
        if (query.field->initializer) dump(out, *query.field->initializer, 1);
    }
    for (const auto &filter : query.filters) {
        out << "only files with:";
        for (const auto &word : filter.words) out << ' ' << (word.whole ? "" : "*") << word.text << (word.whole ? "" : "*");
        for (const auto &needed : filter.kinds) {
            const char *separator = " (";
            for (unsigned k = 0; k < 64; ++k) {
                if (needed.statements >> k & 1) out << separator << "statement " << duck::kindName(duck::StmtKind(k)), separator = " or ";
                if (needed.expressions >> k & 1) out << separator << "expression " << duck::kindName(duck::ExprKind(k)), separator = " or ";
            }
            out << ')';
        }
        out << '\n';
    }
    if (query.statements) {
        out << (query.expression ? "expression pattern:\n" : "statement pattern:\n");
        if (query.expression) dump(out, *query.expression, 1);
        else
            for (const auto &s : *query.statements) dump(out, *s, 1);
    }
    return out.str();
}
} // namespace duckq
