#include "Search.h"
#include "Workers.h"
#include <algorithm>
#include <cctype>
#include <functional>
#include <sstream>
#include <unordered_map>

namespace duckq {
using duck::Expr;
using duck::ExprKind;
using duck::Exprs;
using duck::Stmt;
using duck::StmtKind;
using duck::Stmts;
using duck::Token;
using duck::Type;

const char *kindWord(HitKind kind) {
    switch (kind) {
    case HitKind::Container: return "container";
    case HitKind::Enum: return "enum";
    case HitKind::Block: return "block";
    case HitKind::Function: return "function";
    case HitKind::Method: return "method";
    case HitKind::Constructor: return "constructor";
    case HitKind::Destructor: return "destructor";
    case HitKind::Property: return "property";
    case HitKind::Indexer: return "indexer";
    case HitKind::Markup: return "markup";
    case HitKind::Test: return "test";
    case HitKind::Field: return "field";
    case HitKind::Static: return "static";
    case HitKind::Code: return "code";
    case HitKind::Text: return "text";
    case HitKind::Comment: return "comment";
    case HitKind::Use: return "use";
    case HitKind::Lines: return "lines";
    }
    return "";
}

namespace {
// A name as written in source: locals renamed for macro hygiene carry a
// `$mark` suffix, which no query spells.
std::string plain(const std::string &name) {
    const auto dollar = name.find('$');
    return dollar == std::string::npos ? name : name.substr(0, dollar);
}
std::string lastSegment(const std::string &path) {
    const auto dot = path.rfind('.');
    return dot == std::string::npos ? path : path.substr(dot + 1);
}
bool isHole(const std::string &name) { return name == "_"; }
bool nameFits(const std::string &pattern, const std::string &candidate) {
    return isHole(pattern) || wildcard(pattern, plain(candidate));
}
std::string lower(std::string_view text) {
    std::string s(text);
    for (auto &c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
bool contains(std::string_view text, const std::string &part, bool ignoreCase) {
    return ignoreCase ? lower(text).find(lower(part)) != std::string::npos : text.find(part) != std::string_view::npos;
}

struct Searcher {
    Index &index;
    const SearchOptions &options;
    std::unordered_map<duck::SourceId, size_t> fileOf;
    std::vector<Hit> hits;
    std::vector<char> looked; // By file: the query looked into it.
    bool bareCalls = false;   // `_.Foo(...)` also fits a call without a receiver.

    Searcher(Index &index, const SearchOptions &options) : index(index), options(options), looked(index.files.size()) {}

    // The searched files, inside the scope when there is one, that pass any of the filters.
    std::vector<size_t> candidates(const std::vector<Filter> &filters, bool ignoreCase = false) {
        std::vector<char> inside(index.files.size(), !options.scope);
        if (options.scope)
            for (const auto &range : *options.scope) inside[range.file] = 1;
        std::vector<size_t> files;
        for (size_t i = 0; i < index.files.size(); ++i) {
            if (!index.files[i].searched || !inside[i]) continue;
            if (!options.everyFile && !std::any_of(filters.begin(), filters.end(), [&](const Filter &f) { return index.mayMatch(i, f, ignoreCase); })) continue;
            files.push_back(i);
            looked[i] = 1;
        }
        return files;
    }
    std::vector<size_t> candidates(const std::string &name, bool ignoreCase = false) {
        Filter filter;
        filter.name(name);
        return candidates({filter}, ignoreCase);
    }
    // Every searched file, for what facts answer without looking into code.
    template <class Visit> void eachFile(Visit visit) const {
        for (size_t i = 0; i < index.files.size(); ++i)
            if (index.files[i].searched) visit(i, index.files[i].facts);
    }
    void trees(const std::vector<size_t> &files) {
        index.need(files, Index::Level::Tree);
        for (const auto i : files) fileOf[duck::registerSource(index.files[i].path)] = i;
    }

    void codeHit(HitKind kind, size_t file, int line, int firstLine, int endLine, std::string name) {
        hits.push_back({kind, file, line, 1, firstLine, std::max(endLine, line), true, std::move(name)});
    }
    void declarationHit(const DeclarationFact &d, size_t file, bool code) {
        const auto kind = HitKind(d.kind);
        std::string name(index.files[file].facts.text(d.name));
        if (code) codeHit(kind, file, d.line, d.firstLine, d.endLine, std::move(name));
        else hits.push_back({kind, file, d.line, d.column, d.line, d.line, false, std::move(name)});
    }
    static bool isField(const DeclarationFact &d) { return HitKind(d.kind) == HitKind::Field || HitKind(d.kind) == HitKind::Static; }

    // ---- Types and signatures ----
    static bool typeFits(const Type &p, const Type &c) {
        if (p.base == Type::Record && p.record == AnyType) return true;
        if (p.base != c.base || p.depth != c.depth || p.bits != c.bits || p.extent != c.extent) return false;
        if ((p.base == Type::Record || p.base == Type::Enum) && !nameMatches(p.record, c.record)) return false;
        if (p.element && (!c.element || !typeFits(*p.element, *c.element))) return false;
        if (p.key && (!c.key || !typeFits(*p.key, *c.key))) return false;
        // A bare `Item*` is any heap reference; `Item* x :: null` or `Item* x()` asks for an owner.
        if (p.role == Type::Owner && c.role != Type::Owner) return false;
        return true;
    }
    bool signatureFits(const SignaturePattern &p, const duck::Function &f) const {
        const auto info = describe(f);
        if (info.kind == HitKind::Test) return false;
        if (!isHole(p.name) && !nameMatches(p.name, info.display())) return false;
        if (!p.anyResult && !typeFits(p.result, f.result)) return false;
        const size_t first = f.method ? 1 : 0; // An instance method's first parameter is its receiver.
        const auto &params = f.params;
        std::function<bool(size_t, size_t)> fits = [&](size_t i, size_t j) {
            if (i == p.parameters.size()) return j == params.size();
            const auto &q = p.parameters[i];
            if (q.rest) {
                for (size_t k = j; k <= params.size(); ++k)
                    if (fits(i + 1, k)) return true;
                return false;
            }
            if (j == params.size()) return false;
            if (!q.any && (!typeFits(q.type, params[j].type) || (q.reference && !params[j].reference))) return false;
            return fits(i + 1, j + 1);
        };
        return fits(0, first);
    }

    // ---- Structural matching of code ----
    static bool restExpr(const Expr &e) { return e.kind == ExprKind::Name && e.token.text == std::string(RestHole); }
    static bool restStmt(const Stmt &s) { return s.kind == StmtKind::Expr && s.expr && restExpr(*s.expr); }
    static bool holeExpr(const Expr &e) { return e.kind == ExprKind::Name && isHole(e.token.text.str()); }

    bool exprFits(const Expr *p, const Expr *c) const {
        if (!p) return true; // A part the pattern leaves out matches anything.
        if (!c) return false;
        if (holeExpr(*p)) return true;
        // `_.Rooms` also finds `Rooms` written inside a method, where the
        // receiver is the implicit `this`.
        if (p->kind == ExprKind::Member && c->kind == ExprKind::Name && !p->args.empty() && holeExpr(*p->args[0]))
            return nameFits(p->token.text.str(), c->token.text.str());
        // The parser knows a container's constructor by its name, which a wildcard hides.
        if (p->kind == ExprKind::Call && c->kind == ExprKind::Construct && !p->receiver && p->token.text.str().find('*') != std::string::npos)
            return nameMatches(p->token.text.str(), c->castType.record) && exprsFit(p->args, c->args);
        if (p->kind != c->kind) return false;
        const auto &pt = p->token.text, &ct = c->token.text;
        switch (p->kind) {
        case ExprKind::Name:
        case ExprKind::Member:
        case ExprKind::DuckCall:
        case ExprKind::DuckCheck:
        case ExprKind::DuckExists:
        case ExprKind::TypeMember:
        case ExprKind::ScopeActive:
            if (!nameFits(pt.str(), ct.str())) return false;
            break;
        case ExprKind::Call:
            // The token holds the written path, as in p.Foo; its receiver is matched below.
            if (!nameFits(lastSegment(pt.str()), lastSegment(ct.str()))) return false;
            break;
        case ExprKind::Int:
        case ExprKind::Real:
        case ExprKind::Text:
        case ExprKind::Char:
        case ExprKind::Bool:
        case ExprKind::Binary:
        case ExprKind::Unary:
        case ExprKind::Mutation:
            if (pt != ct) return false;
            break;
        default:
            break;
        }
        if (p->castType != Type::Void && !typeFits(p->castType, c->castType)) return false;
        if (p->receiver && !exprFits(p->receiver.get(), c->receiver.get()) &&
            !(bareCalls && p->kind == ExprKind::Call && !c->receiver && holeExpr(*p->receiver)))
            return false;
        if (!exprsFit(p->args, c->args)) return false;
        if (p->lambda && c->lambda && !stmtsFit(p->lambda->body, c->lambda->body, false)) return false;
        return true;
    }
    // Whether a pattern value such as `Item()` or `Item(...)` describes the
    // object an owning declaration with no value builds: its type, no arguments.
    bool builds(const Expr &p, const Type &type) const {
        if (holeExpr(p)) return true;
        if ((p.kind != ExprKind::Call && p.kind != ExprKind::Construct) || p.receiver || !type.depth) return false;
        const auto name = p.kind == ExprKind::Construct ? p.castType.record : p.token.text.str();
        if (!nameMatches(name, type.record)) return false;
        return p.args.empty() || (p.args.size() == 1 && restExpr(*p.args[0]));
    }
    bool exprsFit(const Exprs &p, const Exprs &c) const {
        std::function<bool(size_t, size_t)> fits = [&](size_t i, size_t j) {
            if (i == p.size()) return j == c.size();
            if (restExpr(*p[i])) {
                for (size_t k = j; k <= c.size(); ++k)
                    if (fits(i + 1, k)) return true;
                return false;
            }
            return j < c.size() && exprFits(p[i].get(), c[j].get()) && fits(i + 1, j + 1);
        };
        return fits(0, 0);
    }
    // An empty pattern body matches any body, so `for _ : xs` finds every loop over xs.
    // With `open`, the candidate may have more statements after the match.
    bool stmtsFit(const Stmts &p, const Stmts &c, bool open, size_t from = 0) const {
        if (p.empty() && !open) return true;
        std::function<bool(size_t, size_t)> fits = [&](size_t i, size_t j) {
            if (i == p.size()) return open || j == c.size();
            if (restStmt(*p[i])) {
                for (size_t k = j; k <= c.size(); ++k)
                    if (fits(i + 1, k)) return true;
                return false;
            }
            return j < c.size() && stmtFits(p[i].get(), c[j].get()) && fits(i + 1, j + 1);
        };
        return fits(0, from);
    }
    bool stmtFits(const Stmt *p, const Stmt *c) const {
        if (!p) return true;
        if (!c) return false;
        if (p->kind == StmtKind::Expr && p->expr && holeExpr(*p->expr)) return true;
        if (p->kind != c->kind) {
            // `_ :: x` names any place ownership moves into: a local or a field.
            if (p->kind == StmtKind::Own && isHole(p->name) && c->kind == StmtKind::MoveInto)
                return exprFits(p->expr.get(), c->expr.get());
            // `Item* x` with no value also finds `Item* x()`, which owns what it builds.
            if (!(p->kind == StmtKind::Let && !p->expr && c->kind == StmtKind::Own)) return false;
        }
        // `Item* made()` builds an Item as `made :: Item()` does.
        if (p->kind == StmtKind::Own && c->kind == StmtKind::Own && p->expr && !c->expr) {
            if (!nameFits(p->name, c->name) || (p->type != Type::Void && !typeFits(p->type, c->type))) return false;
            return builds(*p->expr, c->type);
        }
        if (!p->name.empty() && !nameFits(p->name, c->name)) return false;
        if (!p->key.empty() && !nameFits(p->key, c->key)) return false;
        if (p->reverse && !c->reverse) return false;
        if (p->type != Type::Void && !typeFits(p->type, c->type)) return false;
        if (!exprFits(p->expr.get(), c->expr.get())) return false;
        if (!exprFits(p->target.get(), c->target.get())) return false;
        if (!stmtFits(p->initializer.get(), c->initializer.get())) return false;
        if (!stmtFits(p->step.get(), c->step.get())) return false;
        if (!p->labels.empty() && !exprsFit(p->labels, c->labels)) return false;
        if (!stmtsFit(p->body, c->body, false)) return false;
        if (!stmtsFit(p->alternate, c->alternate, false)) return false;
        return true;
    }

    // Files are matched at the same time: the patterns and trees are only read,
    // and each file collects its own hits.
    void code(const Query &query, const std::vector<size_t> &files) {
        std::vector<std::vector<Hit>> found(files.size());
        duck::parallelFor(files.size(), [&](size_t k) {
            auto hit = [&](const Token &token) {
                const auto &t = written(token);
                const auto file = fileOf.find(t.source);
                if (file != fileOf.end()) found[k].push_back({HitKind::Code, file->second, t.line, t.column, t.line, t.line, false, {}});
            };
            Walk walk;
            if (query.expression) {
                walk.onExpr = [&](const Expr &e) {
                    if (exprFits(query.expression, &e)) hit(e.token);
                };
            } else if (query.statements->size() == 1) {
                walk.onStmt = [&, pattern = query.statements->front().get()](const Stmt &s) {
                    if (stmtFits(pattern, &s)) hit(s.token);
                };
            } else {
                walk.onList = [&](const Stmts &list) {
                    for (size_t start = 0; start < list.size(); ++start)
                        if (stmtsFit(*query.statements, list, true, start)) hit(list[start]->token);
                };
            }
            for (const auto &unit : index.files[files[k]].units) walk.unit(unit);
        });
        for (auto &own : found) hits.insert(hits.end(), std::make_move_iterator(own.begin()), std::make_move_iterator(own.end()));
    }

    void declarations(const Query &query, const std::vector<size_t> &files) {
        for (const auto i : files)
        for (const auto &parsed : index.files[i].units) {
            const auto *unit = &parsed;
            if (query.signature) {
                auto add = [&](const duck::Function &f) {
                    if (signatureFits(*query.signature, f))
                        hits.push_back({describe(f).kind, i, f.name.line, f.name.column, f.name.line, f.name.line, false, describe(f).display()});
                };
                for (const auto &f : *unit)
                    if (userFunction(f)) add(f);
                for (const auto &f : unit->tests) add(f);
            }
            if (query.field) {
                const auto &p = *query.field;
                auto add = [&](HitKind kind, const Token &token, const Type &type, const Expr *initializer, std::string display) {
                    if (!nameFits(p.name, lastSegment(token.text.str())) || !typeFits(p.type, type)) return;
                    if (p.owning && type.role != Type::Owner) return;
                    if (p.initializer && !exprFits(p.initializer.get(), initializer)) return;
                    const auto &t = written(token);
                    hits.push_back({kind, i, t.line, t.column, t.line, t.line, false, std::move(display)});
                };
                for (const auto &record : unit->records)
                    for (const auto &field : record.fields)
                        if (!field.parentView)
                            add(HitKind::Field, field.name, field.type, field.initializer.get(),
                                record.name.text.str() + "." + field.name.text.str());
                for (const auto &field : unit->statics)
                    add(HitKind::Static, field.name, field.type, field.initializer.get(), field.name.text.str());
            }
        }
        if (query.statements) code(query, files);
    }

    void functions(const std::string &name) {
        const auto files = candidates(name);
        index.need(files, Index::Level::Declarations);
        for (const auto i : files) {
            const auto &facts = index.files[i].facts;
            for (const auto &d : facts.declarations)
                if (!isField(d) && nameMatches(name, std::string(facts.text(d.name)))) declarationHit(d, i, true);
        }
    }

    bool containers(const Query &query) {
        bool found = false;
        eachFile([&](size_t i, const Facts &facts) {
            for (const auto &fragment : facts.fragments) {
                std::string name(facts.text(fragment.name));
                if (!nameMatches(query.name, name)) continue;
                if (query.enumOnly && !fragment.isEnum) continue;
                if (!query.block) {
                    codeHit(fragment.isEnum ? HitKind::Enum : HitKind::Container, i, fragment.line, fragment.firstLine, fragment.endLine, name);
                    found = true;
                    continue;
                }
                for (std::uint32_t b = 0; b < fragment.blockCount; ++b) {
                    const auto &block = facts.blocks[fragment.firstBlock + b];
                    if (BlockKind(block.kind) != *query.block) continue;
                    codeHit(HitKind::Block, i, block.line, block.line, block.endLine, name + " " + blockOpener(*query.block));
                    found = true;
                }
            }
        });
        return found;
    }

    // Members of a container: fields, functions, statics, nested declarations, tests.
    void outline(const std::string &name) {
        std::set<std::string, std::less<>> names;
        eachFile([&](size_t, const Facts &facts) {
            for (const auto &fragment : facts.fragments)
                if (std::string own(facts.text(fragment.name)); nameMatches(name, own)) names.insert(std::move(own));
        });
        if (names.empty()) throw std::runtime_error("no container named " + name);
        const auto files = candidates(name);
        index.need(files, Index::Level::Declarations);
        for (const auto i : files) {
            const auto &facts = index.files[i].facts;
            for (const auto &d : facts.declarations)
                if (d.container && names.count(facts.text(d.name).substr(0, d.container))) declarationHit(d, i, false);
        }
        eachFile([&](size_t i, const Facts &facts) {
            for (const auto &fragment : facts.fragments) {
                const auto own = facts.text(fragment.name);
                const auto dot = own.rfind('.');
                if (dot != std::string_view::npos && names.count(own.substr(0, dot)))
                    hits.push_back({fragment.isEnum ? HitKind::Enum : HitKind::Container, i, fragment.line, 1, fragment.line,
                                    fragment.line, false, std::string(own)});
            }
        });
    }

    // Every place a name is written: its declarations and its uses.
    void identifier(std::string name) {
        // `_.Playing` (by now `*.Playing`): whatever comes before the dot, even
        // `rooms[0]` or an implicit `this`, so only the name is looked for.
        while (name.compare(0, 2, "*.") == 0) name.erase(0, 2);
        const auto files = candidates(name, options.ignoreCase);
        index.need(files, Index::Level::Tokens);
        // Uses: the dotted name as consecutive tokens, as in World . Spawn.
        std::vector<std::string> parts;
        for (size_t start = 0;;) {
            const auto dot = name.find('.', start);
            parts.push_back(name.substr(start, dot - start));
            if (dot == std::string::npos) break;
            start = dot + 1;
        }
        // Part by part from the end, so `*Desync*` is not every member of a
        // container called that: there its `*` would run across the dot.
        if (options.ignoreCase)
            for (auto &part : parts) part = lower(part);
        auto same = [&](const std::string &part, const std::string &text) { return wildcard(part, options.ignoreCase ? lower(text) : text); };
        auto fits = [&](std::string_view qualified) {
            for (size_t part = parts.size(); part-- > 0;) {
                const auto dot = qualified.rfind('.');
                if (!same(parts[part], std::string(dot == std::string_view::npos ? qualified : qualified.substr(dot + 1)))) return false;
                if (dot == std::string_view::npos) return part == 0;
                qualified = qualified.substr(0, dot);
            }
            return true;
        };
        for (const auto i : files) {
            const auto &facts = index.files[i].facts;
            std::set<int> declared;
            for (const auto &d : facts.declarations)
                if (fits(facts.text(d.name))) {
                    declarationHit(d, i, false);
                    declared.insert(d.line);
                }
            std::set<int> headers; // Lines that declare a container or enum of that name.
            for (const auto &fragment : facts.fragments)
                if (fits(facts.text(fragment.name))) headers.insert(fragment.isEnum ? -fragment.line : fragment.line);
            for (const auto &tokens : index.files[i].tokens)
            for (size_t k = 0; k < tokens.size(); ++k) {
                bool here = true;
                for (size_t part = 0; part < parts.size() && here; ++part) {
                    const size_t at = k + 2 * part;
                    here = at < tokens.size() && word(tokens[at]) &&
                           same(parts[part], tokens[at].text.str()) &&
                           (part == 0 || (!tokens[at - 1].string && tokens[at - 1].text == duck::Tok::Dot));
                }
                const auto &t = tokens[k];
                if (here && !declared.count(t.line) && !t.origin)
                    hits.push_back({headers.count(t.line) ? HitKind::Container : headers.count(-t.line) ? HitKind::Enum : HitKind::Use, i, t.line, t.column, t.line, t.line, false, {}});
            }
        }
    }

    void texts(HitKind kind, const std::string &part) {
        eachFile([&](size_t i, const Facts &facts) {
            for (const auto &t : kind == HitKind::Text ? facts.literals : facts.comments)
                if (contains(facts.text(t.text), part, options.ignoreCase))
                    hits.push_back({kind, i, t.line, t.column, t.line, t.line, false, {}});
        });
    }

    // After finish(): how many more places fit when a call may lack the
    // receiver that the query writes as `_.`.
    size_t withoutReceiver(const Query &query, const std::vector<size_t> &files) {
        if (!query.statements) return 0;
        bool asks = false;
        Walk walk;
        walk.onExpr = [&](const Expr &e) { asks = asks || (e.kind == ExprKind::Call && e.receiver && holeExpr(*e.receiver)); };
        walk.list(*query.statements);
        if (!asks) return 0;
        Searcher wider(index, options);
        wider.fileOf = fileOf;
        wider.bareCalls = true;
        wider.code(query, files);
        wider.finish();
        return wider.hits.size() - hits.size();
    }

    void finish() {
        keepScope(hits, options);
        // File and line order, so results read like the source.
        std::stable_sort(hits.begin(), hits.end(), [](const Hit &a, const Hit &b) {
            return std::tie(a.file, a.line, a.column) < std::tie(b.file, b.line, b.column);
        });
        hits.erase(std::unique(hits.begin(), hits.end(),
                               [](const Hit &a, const Hit &b) {
                                   return a.file == b.file && a.line == b.line && a.column == b.column && a.kind == b.kind;
                               }),
                   hits.end());
    }
};
} // namespace

namespace {
// Sorted, and joined where they overlap: a piped scope can be as long as the hits.
std::vector<Range> joined(std::vector<Range> ranges) {
    std::sort(ranges.begin(), ranges.end(), [](const Range &a, const Range &b) { return std::tie(a.file, a.line) < std::tie(b.file, b.line); });
    size_t kept = 0;
    for (const auto &r : ranges) {
        if (kept && ranges[kept - 1].file == r.file && r.line <= ranges[kept - 1].endLine)
            ranges[kept - 1].endLine = std::max(ranges[kept - 1].endLine, r.endLine);
        else ranges[kept++] = r;
    }
    ranges.resize(kept);
    return ranges;
}
bool covers(const std::vector<Range> &ranges, const Hit &h) {
    const auto after = std::upper_bound(ranges.begin(), ranges.end(), h, [](const Hit &hit, const Range &r) {
        return std::tie(hit.file, hit.line) < std::tie(r.file, r.line);
    });
    return after != ranges.begin() && std::prev(after)->file == h.file && std::prev(after)->endLine >= h.line;
}
} // namespace

void keepScope(std::vector<Hit> &hits, const SearchOptions &options) {
    auto drop = [&](const std::vector<Range> *scope, bool inside) {
        if (!scope) return;
        const auto ranges = joined(*scope);
        hits.erase(std::remove_if(hits.begin(), hits.end(), [&](const Hit &h) { return covers(ranges, h) == inside; }), hits.end());
    };
    drop(options.scope, false);
    drop(options.excluded, true);
}

void merge(Found &into, Found more) {
    into.hits.insert(into.hits.end(), std::make_move_iterator(more.hits.begin()), std::make_move_iterator(more.hits.end()));
    // A declaration's kind says more than that its name is used there, and comes first.
    auto place = [](const Hit &h) { return std::make_tuple(h.file, h.line, h.column, !h.code); };
    std::stable_sort(into.hits.begin(), into.hits.end(), [&](const Hit &a, const Hit &b) {
        return std::make_tuple(place(a), a.kind) < std::make_tuple(place(b), b.kind);
    });
    into.hits.erase(std::unique(into.hits.begin(), into.hits.end(), [&](const Hit &a, const Hit &b) {
        return place(a) == place(b) && (!a.code || a.endLine == b.endLine);
    }), into.hits.end());
    into.unparsed.insert(into.unparsed.end(), more.unparsed.begin(), more.unparsed.end());
    std::sort(into.unparsed.begin(), into.unparsed.end());
    into.unparsed.erase(std::unique(into.unparsed.begin(), into.unparsed.end()), into.unparsed.end());
    into.candidates += more.candidates;
    into.withoutReceiver += more.withoutReceiver;
}

Found search(const Query &query, Index &index, const SearchOptions &options) {
    Searcher searcher(index, options);
    std::vector<size_t> codeFiles;
    switch (query.kind) {
    case QueryKind::Container:
        // A name with a wildcard asks where such names are written, and so does one
        // whose container is outside the scope: the code of some container
        // elsewhere must not hide that.
        if (const bool byName = !query.block && !query.enumOnly; byName && query.name.find('*') != std::string::npos) {
            searcher.identifier(query.name);
            break;
        } else if (byName && (options.scope || options.excluded) && searcher.containers(query)) {
            keepScope(searcher.hits, options);
            if (searcher.hits.empty()) searcher.identifier(query.name);
            break;
        }
        if (!searcher.containers(query)) {
            if (query.enumOnly) throw std::runtime_error("no enum named " + query.name);
            if (query.block) throw std::runtime_error("no container named " + query.name + " has a " + blockOpener(*query.block) + " block");
            searcher.identifier(query.name);
        }
        break;
    case QueryKind::Outline: searcher.outline(query.name); break;
    case QueryKind::Function: searcher.functions(query.name); break;
    case QueryKind::Declaration:
    case QueryKind::Code: {
        const auto files = searcher.candidates(query.filters);
        searcher.trees(files);
        codeFiles = files;
        if (query.kind == QueryKind::Code) searcher.code(query, files);
        else searcher.declarations(query, files);
        break;
    }
    case QueryKind::Literal: {
        const auto needle = options.ignoreCase ? lower(query.written) : query.written;
        for (const auto file : searcher.candidates(std::vector<Filter>(1))) {
            const int count = index.lineCount(file);
            for (int line = 1; line <= count; ++line) {
                auto text = index.lineText(file, line);
                if (options.ignoreCase) text = lower(text);
                const auto at = text.find(needle);
                if (at != std::string::npos)
                    searcher.hits.push_back({HitKind::Text, file, line, int(at + 1), line, line, false, {}});
            }
        }
        break;
    }
    case QueryKind::Text: searcher.texts(HitKind::Text, query.text); break;
    case QueryKind::Comment: searcher.texts(HitKind::Comment, query.text); break;
    }
    searcher.finish();
    Found found;
    if (query.kind == QueryKind::Code) found.withoutReceiver = searcher.withoutReceiver(query, codeFiles);
    for (size_t i = 0; i < index.files.size(); ++i) {
        found.candidates += size_t(searcher.looked[i]);
        if (query.kind != QueryKind::Literal && searcher.looked[i] && (index.files[i].facts.flags() & (LexFailed | ParseFailed | ParsedPartly))) found.unparsed.push_back(i);
    }
    found.hits = std::move(searcher.hits);
    return found;
}

fs::path writtenPath(const std::string &written, const fs::path &workingFolder) {
    auto name = written;
#ifdef _WIN32
    // Git Bash leaves /c/Epic/A.dk:5 as it is, though it turns /c/Epic/A.dk into C:/Epic/A.dk.
    if (name.size() > 3 && name[0] == '/' && name[2] == '/' && std::isalpha(static_cast<unsigned char>(name[1])))
        name = std::string(1, name[1]) + ":" + name.substr(2);
#endif
    return (workingFolder / fs::u8path(name)).lexically_normal();
}
namespace {
// Paths compare by this, not by how they are printed: that depends on the working folder.
std::string pathKey(const fs::path &path) {
    auto name = path.lexically_normal().generic_u8string();
    while (name.size() > 1 && name.back() == '/') name.pop_back();
#ifdef _WIN32
    name = lower(name);
#endif
    return name;
}
} // namespace

std::vector<size_t> filesNamed(const std::string &written, const Index &index) {
    const auto name = fs::u8path(written);
    const auto key = pathKey(name);
    std::vector<size_t> own, others;
    if (name.has_root_path() || key.compare(0, 2, "..") == 0) return own;
    for (size_t i = 0; i < index.files.size(); ++i) {
        const auto path = pathKey(fs::u8path(index.files[i].path));
        if (path.size() > key.size() && path[path.size() - key.size() - 1] == '/' && path.compare(path.size() - key.size(), key.size(), key) == 0)
            (index.files[i].searched ? own : others).push_back(i);
    }
    return own.empty() ? others : own;
}

std::vector<Range> scopeRanges(const std::string &scope, const fs::path &workingFolder, Index &index) {
    std::vector<Range> ranges;
    if (std::find(index.modules.begin(), index.modules.end(), scope) != index.modules.end()) {
        for (size_t i = 0; i < index.files.size(); ++i)
            if (index.files[i].module == scope) ranges.push_back({i, 1, LastLine});
        return ranges;
    }
    // A slash anywhere, even a trailing one as in `Game/`, a .dk name, or only
    // dots make it a path to a folder or file: `in Source/World`, `in ..`.
    const bool path = scope.find_first_of("/\\") != std::string::npos || scope.find_first_not_of('.') == std::string::npos ||
                      (scope.size() > 3 && scope.compare(scope.size() - 3, 3, ".dk") == 0);
    auto under = [&] {
        const auto written = writtenPath(scope, workingFolder);
        auto add = [&](const std::string &folder) {
            for (size_t i = 0; i < index.files.size(); ++i) {
                const auto file = pathKey(fs::u8path(index.files[i].path));
                if (file == folder || file.rfind(folder + "/", 0) == 0) ranges.push_back({i, 1, LastLine});
            }
        };
        add(pathKey(written));
        std::error_code error;
        if (ranges.empty()) // Through a link, perhaps.
            if (const auto real = fs::weakly_canonical(written, error); !error) add(pathKey(real));
    };
    if (path) {
        under();
        if (ranges.empty() && scope.size() > 3 && scope.compare(scope.size() - 3, 3, ".dk") == 0)
            for (const auto i : filesNamed(scope, index)) ranges.push_back({i, 1, LastLine});
        if (ranges.empty()) throw std::runtime_error("no source files under " + scope);
        return ranges;
    }
    std::string name = scope;
    const bool function = name.size() > 2 && name.compare(name.size() - 2, 2, "()") == 0;
    if (function) {
        name.resize(name.size() - 2);
        SearchOptions everywhere;
        Searcher searcher(index, everywhere);
        const auto files = searcher.candidates(name);
        index.need(files, Index::Level::Declarations);
        for (const auto i : files) {
            const auto &facts = index.files[i].facts;
            for (const auto &d : facts.declarations)
                if (!Searcher::isField(d) && nameMatches(name, std::string(facts.text(d.name)))) ranges.push_back({i, d.line, d.endLine});
        }
    } else
        for (size_t i = 0; i < index.files.size(); ++i) {
            if (!index.files[i].searched) continue;
            const auto &facts = index.files[i].facts;
            for (const auto &fragment : facts.fragments)
                if (nameMatches(name, std::string(facts.text(fragment.name)))) ranges.push_back({i, fragment.line, fragment.endLine});
        }
    if (ranges.empty() && !function) under(); // `in Tests`, when nothing else is called that.
    if (ranges.empty()) throw std::runtime_error("nothing named " + scope + " to search in");
    return ranges;
}

std::vector<Range> pipedRanges(const std::string &text, const fs::path &workingFolder, const Index &index, size_t &unknown) {
    std::unordered_map<std::string, size_t> files;
    for (size_t i = 0; i < index.files.size(); ++i)
        if (index.files[i].searched) files.emplace(pathKey(fs::u8path(index.files[i].path)), i);
    std::unordered_map<std::string, size_t> known; // By path as written; index.files.size() for one not searched.
    auto lineNumber = [](const std::string &s, size_t &at) {
        int value = 0;
        while (at < s.size() && std::isdigit(static_cast<unsigned char>(s[at])) && value < LastLine / 10 - 1) value = value * 10 + (s[at++] - '0');
        return value;
    };

    std::vector<Range> ranges;
    unknown = 0;
    bool anyText = false, named = false;
    bool declared = false; // The last line named a declaration, so its code may follow.
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto start = line.find_first_not_of(" \t");
        if (start == std::string::npos) {
            declared = false; // A blank line ends a declaration's code.
            continue;
        }
        // "   57 |     Update(...)": code of the declaration above.
        if (size_t at = line.compare(start, 2, "> ") == 0 ? line.find_first_not_of(' ', start + 1) : start; at != std::string::npos && declared && std::isdigit(static_cast<unsigned char>(line[at]))) {
            const int number = lineNumber(line, at);
            if (line.compare(at, 2, " |") == 0) {
                ranges.back().line = std::min(ranges.back().line, number);
                ranges.back().endLine = std::max(ranges.back().endLine, number);
                continue;
            }
        }
        declared = false;
        if (!anyText && line[start] == '[') throw std::runtime_error("`in -` reads plain results; leave out --json in the search before it");
        anyText = true;
        // The path ends at the first ".dk" that ends a word. A context line,
        // "path.dk-33-  code", is not a result.
        size_t end = line.find(".dk", start);
        while (end != std::string::npos && end + 3 < line.size() && line[end + 3] != ':' && line[end + 3] != '-' && line[end + 3] != ' ')
            end = line.find(".dk", end + 3);
        if (end == std::string::npos) continue;
        end += 3;
        if (end < line.size() && line[end] == '-') continue;
        const auto written = line.substr(start, end - start);
        auto found = known.find(written);
        if (found == known.end()) {
            const auto file = files.find(pathKey(writtenPath(written, workingFolder)));
            found = known.emplace(written, file == files.end() ? index.files.size() : file->second).first;
            unknown += file == files.end();
        }
        named = true;
        if (found->second == index.files.size()) continue;
        Range range{found->second, 1, LastLine};
        if (end < line.size() && line[end] == ':') {
            const int number = lineNumber(line, ++end);
            if (number) {
                range.line = range.endLine = number;
                declared = line.compare(end, 2, ": ") == 0; // No column: duckq's heading above code.
                // A heading that ends in (595-640) tells the lines when only parts of them follow.
                if (const auto open = line.rfind(" ("); declared && open != std::string::npos && line.back() == ')' && line.compare(end, 8, ": lines ") != 0) {
                    size_t at = open + 2;
                    const int from = lineNumber(line, at);
                    const int to = at < line.size() && line[at] == '-' ? lineNumber(line, ++at) : 0;
                    if (from && to >= from && at + 1 == line.size()) range.line = from, range.endLine = to;
                }
            }
        }
        ranges.push_back(range);
    }
    if (anyText && !named)
        throw std::runtime_error("what was piped in names no .dk files; `in -` takes duckq results or lines starting with path.dk or path.dk:line");
    if (named && ranges.empty()) throw std::runtime_error("none of the piped .dk files are in this project; run both searches in the same folder");
    return ranges;
}

std::vector<Hit> list(ListKind kind, Index &index) {
    SearchOptions options;
    Searcher searcher(index, options);
    const auto files = searcher.candidates({Filter()});
    if (kind == ListKind::Containers || kind == ListKind::Enums) {
        for (const auto i : files)
            for (const auto &fragment : index.files[i].facts.fragments)
                if ((fragment.isEnum != 0) == (kind == ListKind::Enums))
                    searcher.hits.push_back({fragment.isEnum ? HitKind::Enum : HitKind::Container, i, fragment.line, 1, fragment.line,
                                             fragment.line, false, std::string(index.files[i].facts.text(fragment.name))});
    } else {
        index.need(files, Index::Level::Declarations);
        for (const auto i : files)
            for (const auto &d : index.files[i].facts.declarations) {
                const auto own = HitKind(d.kind);
                const bool listed = kind == ListKind::Statics ? own == HitKind::Static
                                  : kind == ListKind::Tests   ? own == HitKind::Test
                                                              : own != HitKind::Test && !Searcher::isField(d);
                if (listed) searcher.declarationHit(d, i, false);
            }
    }
    searcher.finish();
    return std::move(searcher.hits);
}
} // namespace duckq
