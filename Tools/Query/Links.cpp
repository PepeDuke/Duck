#include "Links.h"
#include "Facts.h"
#include <algorithm>
#include <cstring>
#include <tuple>
#include <unordered_map>

namespace duckq {
using namespace duck;
namespace {
const char *const KindWords[] = {
#define DUCKQ_LINK_WORD(name, word, inverse) word,
    DUCKQ_LINK_KINDS(DUCKQ_LINK_WORD)
#undef DUCKQ_LINK_WORD
};
const char *const SymbolWords[] = {"built in", "container", "enum", "enum member", "field", "static", "property", "function", "method", "constructor",
                                   "destructor", "indexer", "test", "macro", "parameter", "local", "any method", "file statements"};

constexpr LinkKinds Read = bit(LinkKind::Read), Write = bit(LinkKind::Write), Moved = bit(LinkKind::Move), Aliased = bit(LinkKind::Alias),
                    ByReference = bit(LinkKind::Reference), Called = bit(LinkKind::Call), AsValue = bit(LinkKind::Value),
                    Constructed = bit(LinkKind::Construct), InPath = bit(LinkKind::Path);

// What using a part of a place, as in a.b = 1, does to the place itself.
LinkKinds ofBase(LinkKinds use, bool behindPointer) {
    if (behindPointer) return Read;
    if (use & Moved) return Write;
    const auto kept = use & (Read | Write | ByReference);
    return kept ? kept : Read;
}
std::string before(const std::string &path) { // "A.B" of A.B.C, or empty.
    const auto dot = path.rfind('.');
    return dot == std::string::npos ? std::string() : path.substr(0, dot);
}

using At = std::tuple<SourceId, int, int>;
At at(const Token &t) { return {t.source, t.line, t.column}; }
// A name as one function sees it. Macro output repeats places, so the mark
// and the text belong to it.
using Seen = std::tuple<int, int, unsigned, SourceId, const std::string *>;
Seen seen(const Token &t) { return {t.line, t.column, t.mark, t.source, &t.text.str()}; } // Equal texts are one.

// Links while they are gathered.
struct Draft {
    std::vector<std::uint32_t> files, failed;
    std::vector<Symbol> symbols;
    std::vector<Link> links;
    std::string texts = std::string(1, '\0'); // Each ends with a zero; the first is empty.
    std::unordered_map<std::string, std::uint32_t> places;

    std::uint32_t text(const std::string &value) {
        if (value.empty()) return 0;
        const auto [found, added] = places.emplace(value, std::uint32_t(texts.size()));
        if (added) texts.append(value.c_str(), value.size() + 1);
        return found->second;
    }
};
struct BlockHead {
    std::uint32_t symbols, links, files, failed, texts, unused;
};
static_assert(sizeof(Symbol) == 28 && sizeof(Link) == 24 && std::is_trivially_copyable_v<Symbol> && std::is_trivially_copyable_v<Link>,
              "they are written to index files as they are in memory");

class Collector {
    const Program &program, &imports;
    const CheckedModule &module;
    const Symbols &symbols;
    const MacroTable &macros;
    Draft out;
    std::unordered_map<std::string, std::uint32_t> known; // Symbols by kind and key.
    std::unordered_map<SourceId, std::uint32_t> files;
    std::unordered_map<std::uint32_t, std::uint32_t> paths; // The same by the text of their path.
    const EarlierLinks &earlier;
    std::vector<char> settled; // By source: its links are the earlier ones.
    std::map<std::string, const WrittenName *> containers; // Declared anywhere, also those with only static blocks.
    std::map<std::string, std::string> tests;              // Names of tests by their functions' keys.

    // Of the function being read.
    static const FunctionAnalysis &none() {
        static const FunctionAnalysis empty;
        return empty;
    }
    const FunctionAnalysis *a = &none();
    const Usings *usings = nullptr;
    std::string container;
    At ownName;
    std::uint32_t from = 0;
    bool whole = true; // It has no errors, so what nothing is known about is not a name of the program.
    std::string literal; // The container that the { X: 1 } being read builds.
    std::vector<std::pair<Seen, const NameUse *>> locals; // Sorted.

    // Types as written, by place, with what is found out about each.
    struct TypeUse {
        const WrittenName *name;
        LinkKinds kinds = 0;
        std::uint32_t from = 0;
        bool operator<(const TypeUse &o) const { return at(name->token) < at(o.name->token); }
    };
    std::vector<TypeUse> types;
    std::vector<std::pair<At, const WrittenName *>> declaredLocals;
    struct Extent {
        At first, last;
        std::uint32_t symbol;
    };
    std::vector<Extent> extents;

    std::uint32_t file(SourceId source) {
        if (!source) return NoFile;
        const auto [found, added] = files.emplace(source, 0);
        if (added) found->second = file(sourcePath(source));
        return found->second;
    }
    std::uint32_t file(const std::string &path) {
        const auto [found, added] = paths.emplace(out.text(path), std::uint32_t(out.files.size()));
        if (added) out.files.push_back(found->first);
        return found->second;
    }
    bool isSettled(SourceId source) const { return source < settled.size() && settled[source]; }
    static std::string identity(SymbolKind kind, const std::string &key) { return char('A' + int(kind)) + key; }
    std::uint32_t symbol(SymbolKind kind, const std::string &key, const Token *declared, const std::string &name, const std::string &detail = {},
                         const std::string &within = {}) {
        const auto [found, added] = known.emplace(identity(kind, key + within), std::uint32_t(out.symbols.size()));
        if (!added) return found->second;
        Symbol s;
        s.kind = kind, s.key = out.text(key), s.name = out.text(name), s.detail = out.text(detail);
        if (declared) {
            const auto &place = written(*declared);
            s.file = file(place.source), s.line = place.line, s.column = place.column;
        }
        out.symbols.push_back(s);
        return found->second;
    }
    void link(std::uint32_t to, const Token &token, LinkKinds kinds, std::uint32_t by) {
        const auto &place = written(token);
        if (place.source && kinds && !isSettled(place.source)) out.links.push_back({by, to, file(place.source), place.line, place.column, kinds});
    }
    void link(std::uint32_t to, const Token &token, LinkKinds kinds) { link(to, token, kinds, from); }
    // A name of the language: it is not one of the program's, whatever it is like.
    void builtin(const Token &token, LinkKinds kinds = Read) { link(0, token, kinds); }

    // ---- Symbols by the compiler's keys ----
    // A container or enum, or 0 for one the language has, such as vec3.
    std::uint32_t typeSymbol(const std::string &key) {
        if (const auto found = symbols.enums.find(key); found != symbols.enums.end())
            return symbol(SymbolKind::Enum, key, &found->second.declaration, key, typeName(found->second.type));
        if (nativeMath(key)) return 0;
        const auto found = symbols.records.find(key);
        if (found == symbols.records.end()) {
            const auto declared = containers.find(key);
            return symbol(SymbolKind::Container, key, declared == containers.end() ? nullptr : &declared->second->token, key);
        }
        std::string parents;
        for (const auto &parent : found->second.parents) parents += (parents.empty() ? ": " : ", ") + parent.text;
        return symbol(SymbolKind::Container, key, &found->second.name, key, parents);
    }
    static std::string signatureOf(const std::string &name, const Signature &s, const FunctionInfo &info) {
        const bool made = info.kind == HitKind::Constructor || info.kind == HitKind::Destructor;
        std::string text = (made ? std::string() : typeName(s.result) + " ") + name + "(";
        for (size_t i = s.method ? 1 : 0, first = i; i < s.parameters.size(); ++i)
            text += (i > first ? ", " : "") + typeName(s.parameters[i].type) + (s.parameters[i].reference ? "&" : "") + " " + s.parameters[i].name.text;
        return text + ")";
    }
    static bool endsWith(const std::string &text, const std::string &end) {
        return text.size() > end.size() && text.compare(text.size() - end.size(), end.size(), end) == 0;
    }
    std::uint32_t functionSymbol(const std::string &key) {
        const auto found = symbols.find(key);
        const Signature *signature = found == symbols.end() ? nullptr : &found->second;
        // What the compiler makes for a declaration belongs to it.
        if (endsWith(key, "$eval") || endsWith(key, "$fini")) return staticSymbol(key.substr(0, key.size() - 5));
        if (key.rfind("$exec", 0) == 0) return symbol(SymbolKind::Script, key, signature ? &signature->declaration : nullptr, "file statements");
        const auto member = memberName(key);
        if (member.rfind("default$", 0) == 0) return fieldSymbol(before(key), member.substr(8));
        if (member == "$markup") return typeSymbol(before(key));

        Function shape;
        shape.name.text = key;
        if (const auto test = tests.find(key); test != tests.end()) shape.testName = test->second;
        const auto info = describe(shape);
        const auto name = info.display();
        auto kind = SymbolKind::Function;
        switch (info.kind) {
        case HitKind::Test: kind = SymbolKind::Test; break;
        case HitKind::Constructor: kind = SymbolKind::Constructor; break;
        case HitKind::Destructor: kind = SymbolKind::Destructor; break;
        case HitKind::Indexer: kind = SymbolKind::Indexer; break;
        case HitKind::Method: kind = SymbolKind::Method; break;
        case HitKind::Property: { // Its two accessors are one thing with one name.
            const auto getter = symbols.find(getterKey(info.container, info.member)), setter = symbols.find(setterKey(info.container, info.member));
            const bool get = getter != symbols.end(), set = setter != symbols.end();
            const auto *declared = get ? &getter->second : set ? &setter->second : signature;
            const auto type = get ? getter->second.result : set && !setter->second.parameters.empty() ? setter->second.parameters.back().type : Type();
            return symbol(SymbolKind::Property, name, declared ? &declared->declaration : nullptr, name,
                          typeName(type) + (!set ? " (read only)" : !get ? " (write only)" : ""));
        }
        default: break;
        }
        return symbol(kind, key, signature ? &signature->declaration : nullptr, name, signature ? signatureOf(name, *signature, info) : "");
    }
    std::uint32_t staticSymbol(const std::string &key) {
        const auto found = symbols.statics.find(key);
        if (found == symbols.statics.end()) return symbol(SymbolKind::Static, key, nullptr, key);
        const auto &info = found->second;
        return symbol(SymbolKind::Static, key, &info.declaration, key, (info.constant ? "#" : "") + typeName(info.scope.empty() ? info.type : info.scopedType));
    }
    std::uint32_t fieldSymbol(const std::string &record, const std::string &name) {
        if (nativeMath(record)) return 0;
        const auto key = record + "." + name;
        if (const auto found = symbols.records.find(record); found != symbols.records.end())
            for (const auto &field : found->second.fields) {
                if (field.name.text != name) continue;
                if (field.parentView) return typeSymbol(field.type.record); // this.Parent
                return symbol(SymbolKind::Field, key, &field.name, key, typeName(field.scope.empty() ? field.type : field.scopedType));
            }
        return symbol(SymbolKind::Field, key, nullptr, key);
    }
    // The field at these indices, through the states of parents.
    std::uint32_t fieldSymbol(std::string record, const std::vector<size_t> &path) {
        for (size_t i = 0; i < path.size(); ++i) {
            const auto found = symbols.records.find(record);
            if (found == symbols.records.end() || path[i] >= found->second.fields.size()) return 0;
            const auto &field = found->second.fields[path[i]];
            if (i + 1 == path.size()) return fieldSymbol(record, field.name.text.str());
            record = field.type.record;
        }
        return 0;
    }
    std::uint32_t memberSymbol(const std::string &enumName, size_t index) {
        const auto found = symbols.enums.find(enumName);
        if (found == symbols.enums.end() || index >= found->second.members.size()) return 0;
        const auto &member = found->second.members[index];
        const auto key = enumName + "." + member.text;
        return symbol(SymbolKind::EnumMember, key, &member, key, index < found->second.values.size() ? found->second.values[index] : "");
    }
    std::uint32_t macroSymbol(const std::string &name) {
        const auto macro = macros.find(name);
        return symbol(SymbolKind::Macro, name, macro == macros.end() ? nullptr : &macro->second.name, name);
    }
    // `declared` has the place of the statement, and the local's name.
    std::uint32_t localSymbol(const Token &declared, SymbolKind kind = SymbolKind::Local, const Type *type = nullptr) {
        const auto name = declared.text.str();
        const Token *place = &declared;
        if (kind == SymbolKind::Local) {
            auto found = std::lower_bound(declaredLocals.begin(), declaredLocals.end(), at(declared),
                                          [](const auto &one, const At &first) { return one.first < first; });
            for (; found != declaredLocals.end() && std::get<0>(found->first) == declared.source; ++found)
                if (found->second->name == name) {
                    place = &found->second->token;
                    break;
                }
        }
        const auto &shown = written(*place);
        const auto key = std::to_string(shown.line) + ":" + std::to_string(shown.column) + ":" + name;
        const auto within = "@" + std::to_string(file(shown.source));
        // A parameter and a local never share a place, so either kind finds it.
        if (const auto found = known.find(identity(SymbolKind::Parameter, key + within)); found != known.end()) return found->second;
        return symbol(kind, key, place, name.substr(0, name.find('$')), type ? typeName(*type) : "", within);
    }
    static bool hidden(const std::string &name) { return name.empty() || name[0] == '$'; }

    // ---- Paths to containers ----
    // The container or enum a written path names where the code is, or 0.
    std::uint32_t resolveType(const std::string &path) {
        auto exists = [&](const std::string &name) { return symbols.records.count(name) || symbols.enums.count(name) || containers.count(name); };
        for (auto scope = container;; scope = before(scope)) {
            const auto inner = scope.empty() ? path : scope + "." + path;
            if (exists(inner)) return typeSymbol(inner);
            if (usings && *usings)
                for (const auto &one : **usings)
                    if (one.level == scope && exists(one.target + "." + path)) return typeSymbol(one.target + "." + path);
            if (scope.empty()) return 0;
        }
    }
    static bool dotted(const Expr &e, std::string &path) {
        if (e.kind == ExprKind::Name) {
            path = e.token.text;
            return true;
        }
        if (e.kind != ExprKind::Member || e.args.empty() || !dotted(*e.args[0], path)) return false;
        path += "." + e.token.text;
        return true;
    }
    // Links the names of containers before a static member. False when e is
    // no such path.
    bool path(const Expr &e) {
        std::string text;
        if (!dotted(e, text)) return false;
        const auto to = resolveType(text);
        if (!to) return false;
        link(to, e.token, InPath);
        if (e.kind == ExprKind::Member) path(*e.args[0]);
        return true;
    }

    // ---- Expressions ----
    duck::Type typeOf(const Expr &e) const {
        const auto found = a->expressionTypes.find(&e);
        return found == a->expressionTypes.end() ? duck::Type() : found->second;
    }
    // A local nobody wrote there: a macro's own, or the value of a setter,
    // which stands where the property's name does.
    bool unwritten(const Token &declaration) const {
        return declaration.mark || declaration.text.find('$') != std::string::npos || (declaration.text == Tok::ImplicitValue && at(declaration) == ownName);
    }
    bool local(const Token &token, LinkKinds use) {
        const auto key = seen(token);
        const auto found = std::lower_bound(locals.begin(), locals.end(), key, [](const auto &one, const Seen &k) { return one.first < k; });
        if (found == locals.end() || found->first != key) return false;
        const auto &name = *found->second;
        if (token.text == Tok::This || token.text == Tok::Self || unwritten(name.declaration)) {
            builtin(token, use);
        } else if (name.receiver) {
            MemberPath path;
            if (!symbols.findField(container, token.text, path)) return false;
            link(fieldSymbol(path.declaring, path.field->name.text.str()), token, use);
        } else if (!hidden(token.text)) link(localSymbol(name.declaration), token, use);
        return true;
    }
    // A name or member that stands for something other than an object's field.
    bool named(const Expr &e, LinkKinds use) {
        std::uint32_t to = 0;
        if (const auto field = a->staticFields.find(&e); field != a->staticFields.end()) to = staticSymbol(field->second);
        else if (const auto value = a->functionValues.find(&e); value != a->functionValues.end()) to = functionSymbol(value->second), use = AsValue;
        else if (const auto member = a->enumMembers.find(&e); member != a->enumMembers.end()) to = memberSymbol(typeOf(e).record, member->second);
        else if (a->enumProperties.count(&e) || a->collectionMembers.count(&e) || a->stoppingQueries.count(&e) || a->threadQueries.count(&e)) to = 0;
        else if (const auto property = a->properties.find(&e); property != a->properties.end()) {
            const auto &key = property->second.getter.empty() ? property->second.setter : property->second.getter;
            if (key.empty()) return false;
            to = functionSymbol(key);
        } else if (const auto lookup = a->markupLookups.find(&e); lookup != a->markupLookups.end()) to = typeSymbol(lookup->second.child), use = bit(LinkKind::Markup);
        else if (a->integerConstants.count(&e) && e.kind == ExprKind::Member) to = 0; // Day.Count
        else return false;
        link(to, e.token, use);
        return true;
    }
    void expressions(const Exprs &all, LinkKinds use = Read) {
        for (const auto &e : all) expression(*e, use);
    }
    void arguments(const Expr &e, const std::vector<duck::Parameter> &parameters, size_t offset, size_t first, size_t count) {
        for (size_t i = 0; i < count && first + i < e.args.size(); ++i) {
            const auto *p = i + offset < parameters.size() ? &parameters[i + offset] : nullptr;
            expression(*e.args[first + i], p && p->reference ? ByReference : p && p->type.role == duck::Type::Alias ? Aliased : Read);
        }
    }
    void parts(const Expr &e, const std::vector<PartCall> &calls) {
        for (const auto &call : calls) {
            const auto found = symbols.find(call.key);
            // Parents' constructors that nothing was passed to run by themselves.
            if (call.count || call.path.empty()) link(functionSymbol(call.key), e.token, Called);
            if (found != symbols.end()) arguments(e, found->second.parameters, 1, call.first, call.count);
        }
    }
    // The name before the arguments, when it is a variable: f(1), box.F(1).
    void callee(const Expr &e, LinkKinds use, const std::string *owner = nullptr, const std::vector<size_t> *field = nullptr) {
        if (owner && field && !owner->empty()) {
            link(fieldSymbol(*owner, *field), e.token, use);
            if (e.receiver) expression(*e.receiver, use & Write ? Write : Read);
            return;
        }
        if (local(e.token, use)) return;
        for (auto scope = container;; scope = before(scope)) {
            const auto key = scope.empty() ? e.token.text.str() : scope + "." + e.token.text;
            if (symbols.statics.count(key)) {
                link(staticSymbol(key), e.token, use);
                break;
            }
            if (scope.empty()) break;
        }
        if (e.receiver && !path(*e.receiver)) expression(*e.receiver, Read);
    }
    void through(const Expr &e, const FuncSignature *signature) {
        for (size_t i = 0; i < e.args.size(); ++i)
            expression(*e.args[i], signature && i < signature->parameters.size() && signature->parameters[i].reference ? ByReference : Read);
    }
    // Whether it is this.Parent.
    bool parentView(const Expr &e) const {
        const auto field = a->fieldIndices.find(&e);
        if (e.kind != ExprKind::Member || field == a->fieldIndices.end() || field->second.empty()) return false;
        const auto record = symbols.records.find(typeOf(*e.args[0]).record);
        return record != symbols.records.end() && field->second.back() < record->second.fields.size() && record->second.fields[field->second.back()].parentView;
    }
    void call(const Expr &e) {
        if (const auto indirect = a->indirectCalls.find(&e); indirect != a->indirectCalls.end()) {
            const auto &target = indirect->second;
            callee(e, Called, target.field ? &target.owner : nullptr, &target.path);
            return through(e, target.type.signature.get());
        }
        if (const auto again = a->reinitializations.find(&e); again != a->reinitializations.end()) {
            callee(e, Write, &again->second.owner, &again->second.field);
            return parts(e, again->second.calls);
        }
        if (const auto rest = a->completions.find(&e); rest != a->completions.end()) {
            callee(e, Write);
            return parts(e, rest->second);
        }
        if (const auto built = a->constructions.find(&e); built != a->constructions.end()) {
            auto type = typeOf(e).record;
            if (type.empty()) type = e.castType.record;
            if (!type.empty()) link(typeSymbol(type), e.token, Constructed);
            if (e.receiver) path(*e.receiver);
            return parts(e, built->second);
        }
        const auto target = a->callTargets.find(&e);
        if (target == a->callTargets.end()) {
            // Built in, or not known: then its name is left without a link.
            const bool mutates = a->nativeInPlace.count(&e) || a->fileCalls.count(&e) || a->channelCalls.count(&e) || a->taskCalls.count(&e) ||
                                 memberName(e.token.text) == "Clear";
            if (whole) builtin(e.token, Called);
            if (e.receiver && !path(*e.receiver)) expression(*e.receiver, mutates ? Write : Read);
            return expressions(e.args);
        }
        const auto found = symbols.find(target->second);
        if (e.token.text == Tok::Exec) builtin(e.token, Called);
        else link(functionSymbol(target->second), e.token, Called | (e.receiver && parentView(*e.receiver) ? DirectCall : 0));
        if (found == symbols.end()) return expressions(e.args);
        const auto &signature = found->second;
        if (e.receiver) {
            if (!signature.method) path(*e.receiver);
            else expression(*e.receiver, typeOf(*e.receiver).depth ? Read : ByReference);
        }
        arguments(e, signature.parameters, signature.method ? 1 : 0, 0, e.args.size());
    }
    void expression(const Expr &e, LinkKinds use) {
        switch (e.kind) {
        case ExprKind::Name:
            if (hidden(e.token.text) || named(e, use) || local(e.token, use)) return;
            path(e); // A container, as in GetName(Player).
            return;
        case ExprKind::Member: {
            const bool found = named(e, use);
            if (e.args.empty()) return;
            const auto &base = *e.args[0];
            if (a->staticFields.count(&e) || a->functionValues.count(&e) || a->enumMembers.count(&e) || (found && a->integerConstants.count(&e))) {
                path(base);
                return;
            }
            const auto type = typeOf(base);
            if (!found) {
                if (const auto field = a->fieldIndices.find(&e); field != a->fieldIndices.end()) link(fieldSymbol(type.record, field->second), e.token, use);
                else if (path(e)) return;
            }
            return expression(base, ofBase(use, type.depth != 0));
        }
        case ExprKind::Index:
            if (const auto property = a->properties.find(&e); property != a->properties.end() && !property->second.getter.empty())
                link(functionSymbol(property->second.getter), e.token, Called);
            if (e.args.size() > 1) {
                expression(*e.args[0], ofBase(use, typeOf(*e.args[0]).depth != 0));
                expression(*e.args[1], Read);
            }
            return;
        case ExprKind::Call: return call(e);
        case ExprKind::Invoke: {
            expression(*e.receiver, Called);
            const auto indirect = a->indirectCalls.find(&e);
            return through(e, indirect == a->indirectCalls.end() ? nullptr : indirect->second.type.signature.get());
        }
        case ExprKind::DuckCall:
        case ExprKind::DuckCheck:
        case ExprKind::DuckExists: {
            link(symbol(SymbolKind::AnyMethod, e.token.text, nullptr, ".." + e.token.text), e.token, e.kind == ExprKind::DuckCall ? Called : Read);
            if (e.receiver && !path(*e.receiver)) expression(*e.receiver, Read);
            const auto shape = a->duckCalls.find(&e);
            return arguments(e, shape == a->duckCalls.end() ? std::vector<duck::Parameter>() : shape->second.parameters, 0, 0, e.args.size());
        }
        case ExprKind::Unary:
            if (e.token.text != Tok::Ampersand) return expressions(e.args);
            if (const auto target = a->callTargets.find(&e); target != a->callTargets.end() && !e.args.empty()) { // A callback.
                link(functionSymbol(target->second), e.args[0]->token, AsValue);
                if (e.args[0]->kind == ExprKind::Member) path(*e.args[0]->args[0]);
                return;
            }
            return expressions(e.args, ByReference);
        case ExprKind::Cast:
            if (!e.args.empty()) mark(e.token, e.args[0]->token, bit(LinkKind::Cast));
            return expressions(e.args);
        case ExprKind::Guard: return expressions(e.args, use);
        case ExprKind::Move: return expressions(e.args, Moved);
        case ExprKind::MoveCheck:
            if (e.args.size() > 1) expression(*e.args[0], Write), expression(*e.args[1], Moved);
            return;
        case ExprKind::Mutation:
            for (size_t i = 0; i < e.args.size(); ++i) expression(*e.args[i], i ? Read : Read | Write);
            return;
        case ExprKind::Detached:
            for (size_t i = 0; i < e.args.size(); ++i) expression(*e.args[i], i ? Moved : Read);
            return;
        case ExprKind::FieldInitializer:
            if (const auto field = a->fieldIndices.find(&e); field != a->fieldIndices.end()) link(fieldSymbol(literal, field->second), e.token, Write);
            else if (e.args.size() > 1 && a->expressionTypes.count(e.args[1].get())) expression(*e.args[1], Read);
            else if (whole) builtin(e.token); // The key of a pair.
            if (!e.args.empty()) expression(*e.args[0], Read);
            return;
        case ExprKind::Initializer: {
            const auto own = typeOf(e).record;
            const auto outer = literal;
            for (const auto &one : e.args) {
                literal = own;
                expression(*one, Read);
            }
            literal = outer;
            return;
        }
        case ExprKind::Lambda:
            if (!e.lambda) return;
            for (const auto &p : e.lambda->params) parameter(p);
            parameterTypes(*e.lambda);
            return statements(e.lambda->body);
        case ExprKind::ScopeActive: return builtin(e.token);
        case ExprKind::MarkupTake: return;
        default: break;
        }
        for (const auto &binding : e.bindings) statement(*binding);
        if (e.receiver) expression(*e.receiver, Read);
        expressions(e.args);
    }

    // ---- Statements ----
    static bool place(const Expr &e) { return e.kind == ExprKind::Name || e.kind == ExprKind::Member || e.kind == ExprKind::Index; }
    void declare(const Stmt &s, const std::string &name) {
        if (hidden(name) || s.token.mark || name.find('$') != std::string::npos) return;
        auto token = s.token;
        token.text = name;
        const auto found = a->localTypes.find(&s);
        const auto &type = found == a->localTypes.end() ? s.type : found->second;
        const auto &made = out.symbols[localSymbol(token, SymbolKind::Local, type == duck::Type::Void ? nullptr : &type)];
        if (s.type == duck::Type::Void) return;
        auto end = s.token;
        end.line = made.line, end.column = made.column;
        mark(s.token, end, bit(LinkKind::Local));
    }
    void statements(const Stmts &all) {
        for (const auto &s : all) statement(*s);
    }
    void statement(const Stmt &s) {
        switch (s.kind) {
        case StmtKind::Let:
        case StmtKind::Own: {
            declare(s, s.name);
            if (!s.expr) return;
            const auto type = a->localTypes.find(&s);
            const bool alias = type != a->localTypes.end() && type->second.role == duck::Type::Alias;
            return expression(*s.expr, s.kind == StmtKind::Own && place(*s.expr) ? Moved : alias ? Aliased : Read);
        }
        case StmtKind::MoveInto:
            expression(*s.target, Write);
            return expression(*s.expr, place(*s.expr) ? Moved : Read);
        case StmtKind::ReturnOwner:
            if (s.expr) expression(*s.expr, place(*s.expr) ? Moved : Read);
            return;
        case StmtKind::ForEach:
        case StmtKind::RangeFor: declare(s, s.name), declare(s, s.key); break;
        default:
            if (assignmentOperator(s.kind) == Tok::Empty || !s.target) break;
            expression(*s.target, a->channelSends.count(&s) ? ByReference : s.kind == StmtKind::Assign ? Write : Read | Write);
            if (s.expr) expression(*s.expr, typeOf(*s.target).role == duck::Type::Alias ? Aliased : Read);
            return;
        }
        if (s.initializer) statement(*s.initializer);
        if (s.target) expression(*s.target, Read);
        if (s.expr) expression(*s.expr, Read);
        if (s.step) statement(*s.step);
        for (const auto &label : s.labels) expression(*label, Read);
        statements(s.body);
        statements(s.alternate);
    }

    // ---- Declarations ----
    // Says what the types written between two places are for.
    void mark(const Token &first, const Token &last, LinkKinds kinds, std::uint32_t by = UINT32_MAX) {
        if (first.source != last.source) return;
        auto found = std::lower_bound(types.begin(), types.end(), at(first), [](const TypeUse &t, const At &place) { return at(t.name->token) < place; });
        for (; found != types.end() && at(found->name->token) < at(last); ++found) {
            found->kinds |= kinds;
            if (!found->from) found->from = by == UINT32_MAX ? from : by;
        }
    }
    void parameter(const duck::Parameter &p) {
        if (!hidden(p.name.text) && p.name.text != Tok::This && !unwritten(p.name)) localSymbol(p.name, SymbolKind::Parameter, &p.type);
    }
    void parameterTypes(const Function &f) {
        const auto *last = &f.name;
        for (const auto &p : f.params) {
            if (p.name.text != Tok::This) mark(*last, p.name, bit(LinkKind::Parameter));
            last = &p.name;
        }
    }
    void attributes(const std::vector<Tag> &tags, std::uint32_t by) {
        for (const auto &tag : tags) {
            if (tag.type.empty()) continue;
            auto token = tag.token;
            const auto text = tag.token.text.str();
            if (const auto dot = text.rfind('.'); dot != std::string::npos) {
                link(typeSymbol(tag.type), token, InPath, by);
                token.column += int(dot) + 1;
            }
            link(memberSymbol(tag.type, tag.member), token, bit(LinkKind::Attribute), by);
        }
    }
    void names(const std::vector<NameUse> &all) {
        locals.clear();
        for (const auto &one : all) locals.emplace_back(seen(one.use), &one);
        std::stable_sort(locals.begin(), locals.end(), [](const auto &x, const auto &y) { return x.first < y.first; });
    }
    void function(const Function &f, const FunctionAnalysis &analysis, const std::vector<NameUse> &used, bool failed) {
        a = &analysis, usings = &f.usings;
        names(used);
        const auto key = f.name.text.str();
        container = before(key);
        ownName = at(f.name);
        from = functionSymbol(key);
        whole = !failed;
        if (failed) out.failed.push_back(from);
        if (f.generated) { // Only the value was written by someone.
            if (f.body.empty() || !f.body.front()->expr) return;
            const auto &value = *f.body.front()->expr;
            // A static without one is given a construction at its own name.
            if (at(written(value.token)) != at(written(f.name))) expression(value, Read);
            return;
        }
        if (out.symbols[from].kind == SymbolKind::Property) link(from, f.name, bit(LinkKind::Declare));
        if (!f.script) {
            auto line = f.name;
            line.column = 0;
            mark(line, f.name, bit(LinkKind::Result));
            for (const auto &p : f.params) parameter(p);
            parameterTypes(f);
            if (const auto found = symbols.find(key); found != symbols.end()) attributes(found->second.tags, from);
        }
        statements(f.body);
    }
    // A field or a static: its type and attributes, and the names in its
    // default when no function holds that.
    void variable(const Token &name, std::uint32_t symbol, const std::vector<Tag> *tags, const Expr *initializer, const Usings &visible,
                  const std::string &owner) {
        if (isSettled(written(name).source)) return;
        auto line = name;
        line.column = 0;
        mark(line, name, bit(LinkKind::Field), symbol);
        if (tags) attributes(*tags, symbol);
        if (!initializer || !symbols.constants) return;
        const auto found = symbols.constants->all.find(initializer);
        if (found == symbols.constants->all.end()) return;
        a = &found->second.analysis, usings = &visible, container = owner, from = symbol, whole = true;
        names(found->second.names);
        expression(*initializer, Read);
    }
    void overrides(const std::string &name, const Record &record) {
        const auto methods = name + ".$";
        for (auto method = symbols.lower_bound(methods); method != symbols.end() && method->first.compare(0, methods.size(), methods) == 0; ++method) {
            if (!dispatched(method->first, method->second.method) || isSettled(written(method->second.declaration).source)) continue;
            for (const auto &parent : record.parents) {
                MemberPath path;
                const auto found = symbols.findMethod(parent.text, memberName(method->first), path);
                if (found != symbols.end())
                    link(functionSymbol(found->first), method->second.declaration, bit(LinkKind::Override), functionSymbol(method->first));
            }
        }
    }
    // The function around a place, or 0.
    std::uint32_t holder(const Token &token) const {
        const auto place = at(written(token));
        const auto found = std::upper_bound(extents.begin(), extents.end(), place, [](const At &p, const Extent &e) { return p < e.first; });
        return found != extents.begin() && place < std::prev(found)->last ? std::prev(found)->symbol : 0;
    }
    void declarations() {
        for (const auto &f : program) functionSymbol(f.name.text);
        for (const auto &[name, record] : symbols.records) {
            if (record.imported || nativeMath(name)) continue;
            typeSymbol(name);
            for (const auto &field : record.fields)
                if (!field.parentView && !hidden(field.name.text))
                    variable(field.name, fieldSymbol(name, field.name.text.str()), &field.tags, field.runtimeDefault ? nullptr : field.initializer.get(),
                             field.usings, name);
            overrides(name, record);
        }
        for (const auto &fragment : program.enums) {
            const auto id = typeSymbol(fragment.name.text);
            link(id, fragment.name, bit(LinkKind::Declare), id);
            if (const auto found = symbols.enums.find(fragment.name.text); found != symbols.enums.end())
                for (size_t i = 0; i < found->second.members.size(); ++i) memberSymbol(fragment.name.text, i);
        }
        for (const auto &[name, info] : symbols.statics)
            if (!info.imported) variable(info.declaration, staticSymbol(name), nullptr, info.runtime ? nullptr : info.initializer, info.usings, before(name));
    }
    void writtenNames() {
        for (const auto &type : types)
            link(typeSymbol(type.name->name), type.name->token, type.kinds | bit(LinkKind::Type), type.from ? type.from : holder(type.name->token));
        std::uint32_t declared = 0; // The container whose parents come next, read from the end.
        for (auto at = program.written.rbegin(); at != program.written.rend(); ++at) {
            const auto &name = *at;
            if (isSettled(name.token.source) && name.kind != WrittenName::Container) continue;
            const auto by = holder(name.token);
            switch (name.kind) {
            case WrittenName::Type:
            case WrittenName::Local: break;
            case WrittenName::Tag: link(typeSymbol(name.name), name.token, bit(LinkKind::Markup), by); break;
            case WrittenName::Parent: link(typeSymbol(name.name), name.token, bit(LinkKind::Parent), declared); break;
            case WrittenName::Using: link(typeSymbol(name.name), name.token, bit(LinkKind::Using), by); break;
            case WrittenName::Container:
                declared = typeSymbol(name.name); // Also in a settled file, where its place may be new.
                link(declared, name.token, bit(LinkKind::Declare), declared);
                break;
            case WrittenName::Macro: {
                link(macroSymbol(name.name), name.token, Called, by);
                break;
            }
            }
        }
    }
    // Adds the links of settled files. Symbols get the places they have now:
    // every declaration of the program has been seen when this runs.
    void takeOver(const ModuleLinks &old) {
        std::vector<std::uint32_t> moved(old.symbols.size(), UINT32_MAX), place(old.files.size(), NoFile);
        std::vector<char> keep(old.files.size());
        std::set<std::string> kept;
        for (const auto source : earlier.settled) kept.insert(sourcePath(source));
        for (size_t i = 0; i < old.files.size(); ++i) keep[i] = kept.count(std::string(old.text(old.files[i]))) != 0;
        auto fileNow = [&](std::uint32_t i) {
            if (i != NoFile && place[i] == NoFile) place[i] = file(std::string(old.text(old.files[i])));
            return i == NoFile ? NoFile : place[i];
        };
        auto symbolNow = [&](std::uint32_t i) {
            auto &now = moved[i];
            if (now != UINT32_MAX) return now;
            const auto &s = old.symbols[i];
            const std::string key(old.text(s.key));
            if (s.kind == SymbolKind::Builtin) return now = 0;
            if (s.kind == SymbolKind::Container || s.kind == SymbolKind::Enum) return now = typeSymbol(key);
            if (s.kind == SymbolKind::Macro) return now = macroSymbol(key);
            const auto within = s.kind == SymbolKind::Local || s.kind == SymbolKind::Parameter ? "@" + std::to_string(fileNow(s.file)) : "";
            const auto [found, added] = known.emplace(identity(s.kind, key + within), std::uint32_t(out.symbols.size()));
            if (added) {
                auto copy = s;
                copy.file = fileNow(s.file), copy.key = out.text(key);
                copy.name = out.text(std::string(old.text(s.name))), copy.detail = out.text(std::string(old.text(s.detail)));
                out.symbols.push_back(copy);
            }
            return now = found->second;
        };
        for (std::uint32_t i = 0; i < old.symbols.size(); ++i)
            if (const auto &s = old.symbols[i]; (s.kind == SymbolKind::Local || s.kind == SymbolKind::Parameter) && s.file != NoFile && keep[s.file]) symbolNow(i);
        out.links.reserve(out.links.size() + old.links.size());
        for (const auto &one : old.links)
            if (keep[one.file]) out.links.push_back({symbolNow(one.from), symbolNow(one.to), fileNow(one.file), one.line, one.column, one.kinds});
    }
    // Code checked twice, and a macro's output all at its call, repeat links.
    void unite() {
        auto &links = out.links;
        std::sort(links.begin(), links.end(), [](const Link &x, const Link &y) {
            return std::tie(x.file, x.line, x.column, x.to, x.from) < std::tie(y.file, y.line, y.column, y.to, y.from);
        });
        size_t kept = 0;
        for (const auto &one : links) {
            if (kept) {
                auto &last = links[kept - 1];
                if (last.file == one.file && last.line == one.line && last.column == one.column && last.to == one.to) {
                    last.kinds |= one.kinds;
                    if (!last.from) last.from = one.from;
                    continue;
                }
            }
            links[kept++] = one;
        }
        links.resize(kept);
    }

public:
    Collector(const Program &program, const Program &imports, const CheckedModule &module, const MacroTable &macros, const EarlierLinks &earlier)
        : program(program), imports(imports), module(module), symbols(module.symbols), macros(macros), earlier(earlier) {
        for (const auto source : earlier.settled) {
            if (source >= settled.size()) settled.resize(size_t(source) + 1);
            settled[source] = 1;
        }
    }

    Draft run() {
        out.symbols.emplace_back();
        for (const auto &name : program.written) {
            if (isSettled(name.token.source) && name.kind != WrittenName::Container) continue;
            if (name.kind == WrittenName::Local) declaredLocals.emplace_back(at(name.token), &name);
            else if (name.kind == WrittenName::Container) containers.emplace(name.name, &name);
            else if (name.kind == WrittenName::Type) types.push_back({&name});
        }
        for (const auto &name : imports.written)
            if (name.kind == WrittenName::Container) containers.emplace(name.name, &name);
        std::sort(declaredLocals.begin(), declaredLocals.end());
        std::sort(types.begin(), types.end());
        for (const auto &f : program)
            if (!f.testName.empty()) tests.emplace(f.name.text, f.testName);

        declarations();
        static const std::vector<NameUse> noNames;
        for (size_t i = 0; i < module.functions.size(); ++i) {
            const auto &f = *module.functions[i];
            if (isSettled(f.name.source)) continue;
            const bool analyzed = i < module.analyses.size();
            function(f, analyzed ? module.analyses[i] : none(), i < module.names.size() ? module.names[i] : noNames, !analyzed || module.failed[i]);
            if (!f.generated && !f.script && !f.bodyClose.text.empty()) extents.push_back({at(f.name), at(f.bodyClose), from});
        }
        std::sort(extents.begin(), extents.end(), [](const Extent &x, const Extent &y) { return x.first < y.first; });
        writtenNames();
        if (!earlier.settled.empty()) takeOver(*earlier.links);
        unite();
        return std::move(out);
    }
};
} // namespace

const char *word(LinkKind kind) { return KindWords[size_t(kind)]; }
const char *word(SymbolKind kind) { return SymbolWords[size_t(kind)]; }
std::string words(LinkKinds kinds) {
    std::string text;
    for (size_t i = 0; i < size_t(LinkKind::Count); ++i)
        if (kinds >> i & 1) text += (text.empty() ? "" : ", ") + std::string(KindWords[i]);
    return text;
}

ModuleLinks collectLinks(const Program &program, const Program &imports, const CheckedModule &checked, const MacroTable &macros,
                         const EarlierLinks &earlier) {
    const auto draft = Collector(program, imports, checked, macros, earlier).run();
    const BlockHead head{std::uint32_t(draft.symbols.size()), std::uint32_t(draft.links.size()), std::uint32_t(draft.files.size()),
                         std::uint32_t(draft.failed.size()), std::uint32_t(draft.texts.size()), 0};
    auto bytes = std::make_shared<std::string>();
    auto add = [&](const void *data, size_t size) { bytes->append(static_cast<const char *>(data), size); };
    add(&head, sizeof head);
    add(draft.symbols.data(), draft.symbols.size() * sizeof(Symbol));
    add(draft.links.data(), draft.links.size() * sizeof(Link));
    add(draft.files.data(), draft.files.size() * 4);
    add(draft.failed.data(), draft.failed.size() * 4);
    add(draft.texts.data(), draft.texts.size());
    bytes->shrink_to_fit();
    ModuleLinks result;
    result.view(bytes, *bytes);
    return result;
}

bool ModuleLinks::view(std::shared_ptr<const void> owner, std::string_view bytes) {
    BlockHead head;
    if (bytes.size() < sizeof head) return false;
    std::memcpy(&head, bytes.data(), sizeof head);
    const auto total = sizeof head + size_t(head.symbols) * sizeof(Symbol) + size_t(head.links) * sizeof(Link) + (size_t(head.files) + head.failed) * 4 + head.texts;
    if (total != bytes.size() || !head.symbols || !head.texts || bytes.back()) return false;
    const char *at = bytes.data() + sizeof head;
    auto row = [&](auto &into, size_t count) {
        using T = std::remove_const_t<std::remove_pointer_t<decltype(into.first)>>;
        into = {reinterpret_cast<const T *>(at), count};
        at += count * sizeof(T);
    };
    row(symbols, head.symbols), row(links, head.links), row(files, head.files), row(failed, head.failed);
    texts = at;
    block = bytes;
    memory = std::move(owner);
    return true;
}
} // namespace duckq
