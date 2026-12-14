#include "Search.h"
#include <algorithm>
#include <cctype>
#include <functional>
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
std::string lower(std::string s) {
    for (auto &c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
bool contains(const std::string &text, const std::string &part, bool ignoreCase) {
    return ignoreCase ? lower(text).find(lower(part)) != std::string::npos : text.find(part) != std::string::npos;
}

// What a parsed function is, from its key: Player.$Update is a method,
// Player.$$new$int a constructor, World.Spawn a static function.
struct FunctionInfo {
    HitKind kind = HitKind::Function;
    std::string container, member;
    std::string display() const { return container.empty() ? member : container + "." + member; }
};
FunctionInfo describe(const duck::Function &f) {
    FunctionInfo info;
    if (!f.testName.empty()) {
        info.kind = HitKind::Test;
        const auto dot = f.testName.rfind('.');
        info.container = dot == std::string::npos ? std::string() : f.testName.substr(0, dot);
        info.member = lastSegment(f.testName);
        return info;
    }
    const std::string key = f.name.text.str();
    const auto method = key.find(".$");
    if (method == std::string::npos) {
        const auto dot = key.rfind('.');
        info.container = dot == std::string::npos ? std::string() : key.substr(0, dot);
        info.member = lastSegment(key);
        return info;
    }
    info.container = key.substr(0, method);
    const auto member = key.substr(method + 2);
    const auto own = lastSegment(info.container);
    if (member.rfind("$new", 0) == 0) info.kind = HitKind::Constructor, info.member = own;
    else if (member.rfind("$part", 0) == 0) info.kind = HitKind::Constructor, info.member = "-" + own;
    else if (member.rfind("$destroy", 0) == 0) info.kind = HitKind::Destructor, info.member = "~" + own;
    else if (member.rfind("$markup", 0) == 0) info.kind = HitKind::Markup, info.member = "this";
    else if (member.rfind("get-", 0) == 0 || member.rfind("set-", 0) == 0)
        info.kind = HitKind::Property, info.member = member.substr(4);
    else if (member.rfind("index-", 0) == 0) info.kind = HitKind::Indexer, info.member = "[" + member.substr(6) + "]";
    else info.kind = HitKind::Method, info.member = member;
    return info;
}
bool userFunction(const duck::Function &f) {
    return !f.generated && !f.script && f.name.text.str().find("$lambda") == std::string::npos;
}

struct Searcher {
    const Index &index;
    const SearchOptions &options;
    std::unordered_map<duck::SourceId, size_t> fileOf;
    std::vector<Hit> hits;

    Searcher(const Index &index, const SearchOptions &options) : index(index), options(options) {
        for (size_t i = 0; i < index.files.size(); ++i)
            fileOf[duck::findSource(index.files[i].path.u8string())] = i;
    }

    // Where a token was written: a token copied from a macro body is reported
    // at the outermost call, since that is the code the user wrote there.
    const Token &written(const Token &t) const {
        const Token *at = &t;
        for (auto e = t.origin.get(); e; e = e->call.origin.get()) at = &e->call;
        return *at;
    }
    void lineHit(HitKind kind, const Token &token, std::string name = {}) {
        const auto &t = written(token);
        const auto file = fileOf.find(t.source);
        if (file == fileOf.end()) return;
        hits.push_back({kind, file->second, t.line, t.column, t.line, t.line, false, std::move(name)});
    }
    void codeHit(HitKind kind, size_t file, int line, int firstLine, int endLine, std::string name) {
        hits.push_back({kind, file, line, 1, firstLine, std::max(endLine, line), true, std::move(name)});
    }
    void functionHit(const duck::Function &f, size_t file, bool code) {
        const auto info = describe(f);
        const int line = f.name.line;
        if (!code) {
            hits.push_back({info.kind, file, line, f.name.column, line, line, false, info.display()});
            return;
        }
        const int end = f.bodyClose.text.empty() ? line : f.bodyClose.line;
        codeHit(info.kind, file, line, leadingComments(index.files[file], line), end, info.display());
    }

    template <class Visit> void eachFunction(Visit visit) const {
        for (size_t i = 0; i < index.files.size(); ++i) {
            const auto &file = index.files[i];
            if (!file.searched || !file.parsed) continue;
            for (const auto &f : file.unit)
                if (userFunction(f)) visit(f, i);
            for (const auto &f : file.unit.tests) visit(f, i);
        }
    }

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
        if (p->receiver && !exprFits(p->receiver.get(), c->receiver.get())) return false;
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

    // ---- Walking every statement and expression ----
    struct Walk {
        std::function<void(const Stmts &)> onList;
        std::function<void(const Stmt &)> onStmt;
        std::function<void(const Expr &)> onExpr;
        void list(const Stmts &statements) {
            if (onList) onList(statements);
            for (const auto &s : statements) stmt(*s);
        }
        void stmt(const Stmt &s) {
            if (onStmt) onStmt(s);
            if (s.expr) expr(*s.expr);
            if (s.target) expr(*s.target);
            if (s.initializer) stmt(*s.initializer);
            if (s.step) stmt(*s.step);
            for (const auto &label : s.labels) expr(*label);
            list(s.body);
            list(s.alternate);
        }
        void expr(const Expr &e) {
            if (onExpr) onExpr(e);
            if (e.receiver) expr(*e.receiver);
            for (const auto &arg : e.args) expr(*arg);
            for (const auto &binding : e.bindings) stmt(*binding);
            if (e.lambda) list(e.lambda->body);
        }
    };
    void walkAll(Walk &walk) const {
        for (size_t i = 0; i < index.files.size(); ++i) {
            const auto &file = index.files[i];
            if (!file.searched || !file.parsed) continue;
            for (const auto &f : file.unit) walk.list(f.body);
            for (const auto &f : file.unit.tests) walk.list(f.body);
            for (const auto &record : file.unit.records)
                for (const auto &field : record.fields)
                    if (field.initializer) walk.expr(*field.initializer);
            for (const auto &field : file.unit.statics)
                if (field.initializer) walk.expr(*field.initializer);
        }
    }

    void code(const Query &query) {
        Walk walk;
        if (query.expression) {
            walk.onExpr = [&](const Expr &e) {
                if (exprFits(query.expression, &e)) lineHit(HitKind::Code, e.token);
            };
        } else if (query.statements->size() == 1) {
            const auto *pattern = query.statements->front().get();
            walk.onStmt = [&](const Stmt &s) {
                if (stmtFits(pattern, &s)) lineHit(HitKind::Code, s.token);
            };
        } else {
            walk.onList = [&](const Stmts &list) {
                for (size_t start = 0; start < list.size(); ++start)
                    if (stmtsFit(*query.statements, list, true, start)) lineHit(HitKind::Code, list[start]->token);
            };
        }
        walkAll(walk);
    }

    void declarations(const Query &query) {
        if (query.signature)
            eachFunction([&](const duck::Function &f, size_t file) {
                if (signatureFits(*query.signature, f)) functionHit(f, file, false);
            });
        if (query.field) {
            const auto &p = *query.field;
            auto fits = [&](const std::string &name, const Type &type, const Expr *initializer) {
                if (!nameFits(p.name, lastSegment(name)) || !typeFits(p.type, type)) return false;
                if (p.owning && type.role != Type::Owner) return false;
                return !p.initializer || exprFits(p.initializer.get(), initializer);
            };
            for (size_t i = 0; i < index.files.size(); ++i) {
                const auto &file = index.files[i];
                if (!file.searched || !file.parsed) continue;
                for (const auto &record : file.unit.records)
                    for (const auto &field : record.fields)
                        if (!field.parentView && fits(field.name.text.str(), field.type, field.initializer.get()))
                            lineHit(HitKind::Field, field.name, record.name.text.str() + "." + field.name.text.str());
                for (const auto &field : file.unit.statics)
                    if (fits(field.name.text.str(), field.type, field.initializer.get()))
                        lineHit(HitKind::Static, field.name, field.name.text.str());
            }
        }
        if (query.statements) code(query);
    }

    void functions(const std::string &name) {
        eachFunction([&](const duck::Function &f, size_t file) {
            const auto info = describe(f);
            if (nameMatches(name, info.display())) functionHit(f, file, true);
        });
    }

    bool containers(const Query &query) {
        bool found = false;
        for (const auto &fragment : index.fragments) {
            if (!nameMatches(query.name, fragment.name)) continue;
            if (query.enumOnly && fragment.kind != FragmentKind::Enum) continue;
            const auto kind = fragment.kind == FragmentKind::Enum ? HitKind::Enum : HitKind::Container;
            if (!query.block) {
                codeHit(kind, fragment.file, fragment.line, fragment.firstLine, fragment.endLine, fragment.name);
                found = true;
                continue;
            }
            for (const auto &block : fragment.blocks)
                if (block.kind == *query.block) {
                    codeHit(HitKind::Block, fragment.file, block.line, block.line, block.endLine,
                            fragment.name + " " + blockOpener(block.kind));
                    found = true;
                }
        }
        return found;
    }

    // Members of a container: fields, functions, statics, nested declarations, tests.
    void outline(const std::string &name) {
        std::set<std::string> names;
        for (const auto &fragment : index.fragments)
            if (nameMatches(name, fragment.name)) names.insert(fragment.name);
        if (names.empty()) throw std::runtime_error("no container named " + name);
        for (size_t i = 0; i < index.files.size(); ++i) {
            const auto &file = index.files[i];
            if (!file.searched || !file.parsed) continue;
            for (const auto &record : file.unit.records)
                if (names.count(record.name.text.str()))
                    for (const auto &field : record.fields)
                        if (!field.parentView)
                            lineHit(HitKind::Field, field.name, record.name.text.str() + "." + field.name.text.str());
            for (const auto &field : file.unit.statics) {
                const auto qualified = field.name.text.str();
                const auto dot = qualified.rfind('.');
                if (dot != std::string::npos && names.count(qualified.substr(0, dot)))
                    lineHit(HitKind::Static, field.name, qualified);
            }
        }
        eachFunction([&](const duck::Function &f, size_t file) {
            if (names.count(describe(f).container)) functionHit(f, file, false);
        });
        for (const auto &fragment : index.fragments) {
            const auto dot = fragment.name.rfind('.');
            if (dot != std::string::npos && names.count(fragment.name.substr(0, dot)))
                hits.push_back({fragment.kind == FragmentKind::Enum ? HitKind::Enum : HitKind::Container, fragment.file,
                                fragment.line, 1, fragment.line, fragment.line, false, fragment.name});
        }
    }

    // Every place a name is written: its declarations and its uses.
    void identifier(const std::string &name) {
        std::set<std::pair<size_t, int>> declared;
        eachFunction([&](const duck::Function &f, size_t file) {
            if (nameMatches(name, describe(f).display())) {
                functionHit(f, file, false);
                declared.insert({file, f.name.line});
            }
        });
        for (size_t i = 0; i < index.files.size(); ++i) {
            const auto &file = index.files[i];
            if (!file.searched || !file.parsed) continue;
            for (const auto &record : file.unit.records)
                for (const auto &field : record.fields)
                    if (!field.parentView && nameMatches(name, record.name.text.str() + "." + field.name.text.str())) {
                        lineHit(HitKind::Field, field.name, record.name.text.str() + "." + field.name.text.str());
                        declared.insert({i, field.name.line});
                    }
            for (const auto &field : file.unit.statics)
                if (nameMatches(name, field.name.text.str())) {
                    lineHit(HitKind::Static, field.name, field.name.text.str());
                    declared.insert({i, field.name.line});
                }
        }
        // Uses: the dotted name as consecutive tokens, as in World . Spawn.
        std::vector<std::string> parts;
        for (size_t start = 0;;) {
            const auto dot = name.find('.', start);
            parts.push_back(name.substr(start, dot - start));
            if (dot == std::string::npos) break;
            start = dot + 1;
        }
        for (size_t i = 0; i < index.files.size(); ++i) {
            const auto &file = index.files[i];
            if (!file.searched) continue;
            const auto &tokens = file.tokens;
            for (size_t k = 0; k < tokens.size(); ++k) {
                bool fits = true;
                for (size_t part = 0; part < parts.size() && fits; ++part) {
                    const size_t at = k + 2 * part;
                    fits = at < tokens.size() && word(tokens[at]) &&
                           (options.ignoreCase ? lower(tokens[at].text.str()) == lower(parts[part])
                                               : wildcard(parts[part], tokens[at].text.str())) &&
                           (part == 0 || (!tokens[at - 1].string && tokens[at - 1].text == duck::Tok::Dot));
                }
                if (fits && !declared.count({i, tokens[k].line}) && !tokens[k].origin) lineHit(HitKind::Use, tokens[k]);
            }
        }
    }

    void text(const std::string &part) {
        for (size_t i = 0; i < index.files.size(); ++i) {
            const auto &file = index.files[i];
            if (!file.searched) continue;
            for (const auto &t : file.tokens)
                if (t.string && !t.character && !t.origin && contains(t.text.str(), part, options.ignoreCase))
                    lineHit(HitKind::Text, t);
        }
    }

    void comments(const std::string &part) {
        for (size_t i = 0; i < index.files.size(); ++i) {
            const auto &file = index.files[i];
            if (!file.searched) continue;
            for (const auto &comment : file.comments)
                if (contains(comment.text, part, options.ignoreCase))
                    hits.push_back({HitKind::Comment, i, comment.line, comment.column, comment.line, comment.line, false, {}});
        }
    }

    void finish() {
        if (options.scope) {
            const auto &ranges = *options.scope;
            hits.erase(std::remove_if(hits.begin(), hits.end(),
                                      [&](const Hit &h) {
                                          for (const auto &r : ranges)
                                              if (r.file == h.file && h.line >= r.line && h.line <= r.endLine) return false;
                                          return true;
                                      }),
                       hits.end());
        }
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

std::vector<Hit> search(const Query &query, const Index &index, const SearchOptions &options) {
    Searcher searcher(index, options);
    switch (query.kind) {
    case QueryKind::Container:
        if (!searcher.containers(query)) {
            if (query.block || query.enumOnly) throw std::runtime_error("no container named " + query.name);
            searcher.identifier(query.name);
        }
        break;
    case QueryKind::Outline: searcher.outline(query.name); break;
    case QueryKind::Function: searcher.functions(query.name); break;
    case QueryKind::Declaration: searcher.declarations(query); break;
    case QueryKind::Code: searcher.code(query); break;
    case QueryKind::Text: searcher.text(query.text); break;
    case QueryKind::Comment: searcher.comments(query.text); break;
    }
    searcher.finish();
    return std::move(searcher.hits);
}

std::vector<Range> scopeRanges(const std::string &scope, const Index &index) {
    std::vector<Range> ranges;
    if (std::find(index.modules.begin(), index.modules.end(), scope) != index.modules.end()) {
        for (size_t i = 0; i < index.files.size(); ++i)
            if (index.files[i].module == scope) ranges.push_back({i, 1, index.files[i].lineCount()});
        return ranges;
    }
    // A folder or file, as duckq prints paths: `in Source/World`.
    auto folder = scope;
    std::replace(folder.begin(), folder.end(), '\\', '/');
    while (!folder.empty() && folder.back() == '/') folder.pop_back();
    // A slash anywhere, even a trailing one as in `Game/`, or a .dk name makes it a path.
    const bool path = scope.find_first_of("/\\") != std::string::npos ||
                      (folder.size() > 3 && folder.compare(folder.size() - 3, 3, ".dk") == 0);
    if (path) {
        for (size_t i = 0; i < index.files.size(); ++i) {
            const auto &display = index.files[i].display;
            if (lower(display) == lower(folder) || lower(display).rfind(lower(folder) + "/", 0) == 0)
                ranges.push_back({i, 1, index.files[i].lineCount()});
        }
        if (ranges.empty()) throw std::runtime_error("no source files under " + scope);
        return ranges;
    }
    std::string name = scope;
    const bool function = name.size() > 2 && name.compare(name.size() - 2, 2, "()") == 0;
    if (function) {
        name.resize(name.size() - 2);
        for (size_t i = 0; i < index.files.size(); ++i) {
            const auto &file = index.files[i];
            if (!file.parsed) continue;
            auto add = [&](const duck::Function &f) {
                if (userFunction(f) && nameMatches(name, describe(f).display()))
                    ranges.push_back({i, f.name.line, f.bodyClose.text.empty() ? f.name.line : f.bodyClose.line});
            };
            for (const auto &f : file.unit) add(f);
            for (const auto &f : file.unit.tests) add(f);
        }
    } else
        for (const auto &fragment : index.fragments)
            if (nameMatches(name, fragment.name)) ranges.push_back({fragment.file, fragment.line, fragment.endLine});
    if (ranges.empty()) throw std::runtime_error("nothing named " + scope + " to search in");
    return ranges;
}

std::vector<Hit> list(ListKind kind, const Index &index) {
    SearchOptions options;
    Searcher searcher(index, options);
    switch (kind) {
    case ListKind::Containers:
    case ListKind::Enums:
        for (const auto &fragment : index.fragments) {
            const bool isEnum = fragment.kind == FragmentKind::Enum;
            if (isEnum != (kind == ListKind::Enums)) continue;
            searcher.hits.push_back({isEnum ? HitKind::Enum : HitKind::Container, fragment.file, fragment.line, 1,
                                     fragment.line, fragment.line, false, fragment.name});
        }
        break;
    case ListKind::Functions:
    case ListKind::Tests:
        searcher.eachFunction([&](const duck::Function &f, size_t file) {
            if ((describe(f).kind == HitKind::Test) == (kind == ListKind::Tests)) searcher.functionHit(f, file, false);
        });
        break;
    case ListKind::Statics:
        for (size_t i = 0; i < index.files.size(); ++i)
            if (index.files[i].searched && index.files[i].parsed)
                for (const auto &field : index.files[i].unit.statics)
                    searcher.lineHit(HitKind::Static, field.name, field.name.text.str());
        break;
    }
    searcher.finish();
    return std::move(searcher.hits);
}
} // namespace duckq
