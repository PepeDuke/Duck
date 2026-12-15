#include "Facts.h"
#include "FrontendId.h"
#include <algorithm>
#include <set>
#include <tuple>
#include <cctype>
#include <cstring>
#include <filesystem>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#endif

namespace duckq {
using duck::Tok;
using duck::Token;

static_assert(sizeof(FragmentFact) == 32 && sizeof(BlockFact) == 12 && sizeof(TextFact) == 16 && sizeof(DeclarationFact) == 32 && sizeof(BranchFact) == 28,
              "records are written to index files as they are in memory");
static_assert(sizeof(Facts::Head) % 8 == 0, "a block starts and ends on eight bytes");

std::uint64_t frontendId() { return DUCKQ_FRONTEND_ID; }

// Eight bytes at a time: facts are checked on every query, so this runs over
// the whole index.
std::uint64_t hashText(std::string_view text) {
    constexpr std::uint64_t Prime = 0x9E3779B97F4A7C15ull;
    std::uint64_t h = text.size() * Prime;
    const char *p = text.data();
    size_t left = text.size();
    for (; left >= 8; p += 8, left -= 8) {
        std::uint64_t word;
        std::memcpy(&word, p, 8);
        h = (h ^ word) * Prime;
        h ^= h >> 32;
    }
    std::uint64_t last = 0;
    for (size_t i = 0; i < left; ++i) last |= std::uint64_t(static_cast<unsigned char>(p[i])) << (8 * i);
    h = (h ^ last) * Prime;
    h ^= h >> 29;
    h *= 0xBF58476D1CE4E5B9ull;
    h ^= h >> 32;
    return h ? h : 1; // 0 marks a free slot in the environment's table.
}

FileKey fileKey(const std::string &path) {
    namespace fs = std::filesystem;
#ifdef _WIN32
    // Every query asks this of every file; one system call is the least it takes.
    WIN32_FILE_ATTRIBUTE_DATA info;
    if (!GetFileAttributesExW(fs::u8path(path).c_str(), GetFileExInfoStandard, &info)) return {};
    FileKey key;
    if (!(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) key.size = std::uint64_t(info.nFileSizeHigh) << 32 | info.nFileSizeLow;
    key.time = std::int64_t(std::uint64_t(info.ftLastWriteTime.dwHighDateTime) << 32 | info.ftLastWriteTime.dwLowDateTime);
    return key;
#else
    std::error_code error;
    const fs::directory_entry entry(fs::u8path(path), error);
    if (error || !entry.exists(error)) return {};
    FileKey key;
    if (entry.is_regular_file(error)) key.size = entry.file_size(error);
    key.time = entry.last_write_time(error).time_since_epoch().count();
    if (error) return {};
    return key;
#endif
}

bool word(const Token &t) {
    if (t.string || t.text.empty()) return false;
    const char c = t.text[0];
    return std::isalpha(static_cast<unsigned char>(c)) || c == '_';
}
const Token &written(const Token &t) {
    const Token *at = &t;
    for (auto e = t.origin.get(); e; e = e->call.origin.get()) at = &e->call;
    return *at;
}
bool userFunction(const duck::Function &f) {
    return !f.generated && !f.script && f.name.text.str().find("$lambda") == std::string::npos;
}
FunctionInfo describe(const duck::Function &f) {
    auto lastSegment = [](const std::string &path) {
        const auto dot = path.rfind('.');
        return dot == std::string::npos ? path : path.substr(dot + 1);
    };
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

void Walk::unit(const duck::Program &unit) {
    for (const auto &f : unit) list(f.body);
    for (const auto &f : unit.tests) list(f.body);
    for (const auto &record : unit.records)
        for (const auto &field : record.fields)
            if (field.initializer) expr(*field.initializer);
    for (const auto &field : unit.statics)
        if (field.initializer) expr(*field.initializer);
}
void Walk::list(const duck::Stmts &statements) {
    if (onList) onList(statements);
    for (const auto &s : statements) stmt(*s);
}
void Walk::stmt(const duck::Stmt &s) {
    if (onStmt) onStmt(s);
    if (s.expr) expr(*s.expr);
    if (s.target) expr(*s.target);
    if (s.initializer) stmt(*s.initializer);
    if (s.step) stmt(*s.step);
    for (const auto &label : s.labels) expr(*label);
    list(s.body);
    list(s.alternate);
}
void Walk::expr(const duck::Expr &e) {
    if (onExpr) onExpr(e);
    if (e.receiver) expr(*e.receiver);
    for (const auto &arg : e.args) expr(*arg);
    for (const auto &binding : e.bindings) stmt(*binding);
    if (e.lambda) list(e.lambda->body);
}

// ---- The environment ----
namespace {
std::string_view lastName(std::string_view qualified) {
    const auto at = qualified.find_last_of(".{@");
    return at == std::string_view::npos ? qualified : qualified.substr(at + 1);
}
} // namespace

Environment::Environment(const std::set<std::string> &containerNames, const duck::MacroTable &macroTable) {
    size_t capacity = 64;
    while (capacity < (containerNames.size() + macroTable.size()) * 2) capacity *= 2;
    table.resize(capacity, {0, 0});
    for (const auto &name : containerNames) add(hashText(lastName(name)), hashText(name));
    for (const auto &[name, macro] : macroTable) {
        std::uint64_t value = hashText(name);
        auto mix = [&](const Token &t) { value = value * 31 + hashText(t.text.str()) + (t.string ? 7 : 0); };
        for (const auto &parameter : macro.parameters) {
            for (const auto &t : parameter.type) mix(t);
            mix(parameter.name);
        }
        for (const auto &t : macro.body) mix(t);
        const auto last = hashText(lastName(name));
        add(last, value);
        macros.push_back(last);
    }
    std::sort(macros.begin(), macros.end());
}
void Environment::add(std::uint64_t name, std::uint64_t value) {
    size_t at = size_t(name) & (table.size() - 1);
    while (table[at].name && table[at].name != name) at = (at + 1) & (table.size() - 1);
    table[at].name = name;
    table[at].value += value; // A sum, so the order entries arrive in does not matter.
}
std::uint64_t Environment::seenBy(Slice<std::uint64_t> nameHashes) const {
    std::uint64_t seen = 1;
    if (table.empty()) return seen;
    for (const auto name : nameHashes)
        for (size_t at = size_t(name) & (table.size() - 1); table[at].name; at = (at + 1) & (table.size() - 1))
            if (table[at].name == name) {
                seen += table[at].value * 0x9E3779B97F4A7C15ull;
                break;
            }
    return seen;
}
bool Environment::macro(std::uint64_t nameHash) const { return std::binary_search(macros.begin(), macros.end(), nameHash); }

// ---- Building and viewing a block ----
// The block: Head, name hashes, then the four-byte records, then the text
// pool, padded to eight bytes.
class FactsBuilder {
public:
    Facts::Head head{};
    std::vector<std::uint64_t> nameHashes;
    std::vector<Span> names, containerNames;
    std::vector<FragmentFact> fragments;
    std::vector<BlockFact> blocks;
    std::vector<TextFact> literals, comments;
    std::vector<DeclarationFact> declarations;
    std::vector<BranchFact> branches;
    std::string pool;

    Span put(std::string_view text) {
        const Span span{std::uint32_t(pool.size()), std::uint32_t(text.size())};
        pool.append(text);
        return span;
    }
    Facts build() {
        head.nameCount = std::uint32_t(names.size());
        head.containerNameCount = std::uint32_t(containerNames.size());
        head.fragmentCount = std::uint32_t(fragments.size());
        head.blockCount = std::uint32_t(blocks.size());
        head.literalCount = std::uint32_t(literals.size());
        head.commentCount = std::uint32_t(comments.size());
        head.declarationCount = std::uint32_t(declarations.size());
        head.branchCount = std::uint32_t(branches.size());
        head.poolSize = std::uint32_t(pool.size());
        size_t bytes = sizeof head + nameHashes.size() * 8 + pool.size() +
                       (names.size() + containerNames.size()) * sizeof(Span) + fragments.size() * sizeof(FragmentFact) +
                       blocks.size() * sizeof(BlockFact) + (literals.size() + comments.size()) * sizeof(TextFact) +
                       declarations.size() * sizeof(DeclarationFact) + branches.size() * sizeof(BranchFact);
        bytes = (bytes + 7) / 8 * 8;
        head.bytes = bytes;

        std::shared_ptr<std::uint64_t[]> memory(new std::uint64_t[bytes / 8]);
        memory[bytes / 8 - 1] = 0; // The padding.
        auto *data = reinterpret_cast<char *>(memory.get());
        size_t at = 0;
        auto copy = [&](const void *from, size_t size) {
            if (size) std::memcpy(data + at, from, size);
            at += size;
        };
        auto all = [&](const auto &v) { copy(v.data(), v.size() * sizeof(*v.data())); };
        copy(&head, sizeof head);
        all(nameHashes), all(names), all(containerNames), all(fragments), all(blocks), all(literals), all(comments), all(declarations), all(branches);
        copy(pool.data(), pool.size());
        auto *written = reinterpret_cast<Facts::Head *>(data);
        written->check = hashText({data + 8, bytes - 8});
        return layout(memory, data);
    }
    // Points a view's slices into a block of the size its head tells.
    static Facts layout(std::shared_ptr<const void> owner, const char *data) {
        Facts facts;
        facts.owner = std::move(owner);
        const auto *head = reinterpret_cast<const Facts::Head *>(data);
        facts.head = head;
        const char *at = data + sizeof *head;
        auto take = [&](auto &slice, std::uint32_t count) {
            using T = std::remove_const_t<std::remove_pointer_t<decltype(slice.first)>>;
            slice.first = reinterpret_cast<const T *>(at);
            slice.count = count;
            at += size_t(count) * sizeof(T);
        };
        take(facts.nameHashes, head->nameCount);
        take(facts.names, head->nameCount);
        take(facts.containerNames, head->containerNameCount);
        take(facts.fragments, head->fragmentCount);
        take(facts.blocks, head->blockCount);
        take(facts.literals, head->literalCount);
        take(facts.comments, head->commentCount);
        take(facts.declarations, head->declarationCount);
        take(facts.branches, head->branchCount);
        facts.pool = at;
        return facts;
    }
};

Facts Facts::view(std::shared_ptr<const void> owner, const char *data, size_t available) {
    Head head;
    if (available < sizeof head) return {};
    std::memcpy(&head, data, sizeof head);
    if (head.bytes < sizeof head || head.bytes % 8 || head.bytes > available) return {};
    if (head.check != hashText({data + 8, size_t(head.bytes) - 8})) return {};
    // The hash makes the rest trustworthy: this block is as a builder wrote it.
    return FactsBuilder::layout(std::move(owner), data);
}

namespace {
// The text of a file by line, to find the comments above a declaration.
struct Lines {
    const std::string &text;
    std::vector<size_t> starts{0};
    explicit Lines(const std::string &text) : text(text) {
        for (const char *p = text.data(), *end = p + text.size(); p < end; ++p) {
            p = static_cast<const char *>(std::memchr(p, '\n', size_t(end - p)));
            if (!p) break;
            starts.push_back(size_t(p - text.data()) + 1);
        }
    }
    bool comment(int line) const {
        if (line < 1 || size_t(line) > starts.size()) return false;
        const auto first = text.find_first_not_of(" \t", starts[size_t(line - 1)]);
        return first != std::string::npos && text.compare(first, 2, "//") == 0;
    }
    int leadingComments(int line) const {
        while (line > 1 && comment(line - 1)) --line;
        return line;
    }
};
} // namespace

Facts lexicalFacts(const FileKey &key, const std::string &text, const std::vector<Token> &tokens,
                   const std::vector<duck::Comment> &comments, const duck::Branches &branches, const std::string &error) {
    std::vector<const std::vector<Token> *> views{&tokens};
    for (const auto &other : branches.others) views.push_back(&other);
    FactsBuilder b;
    b.head.size = key.size;
    b.head.time = key.time;
    b.pool.reserve(text.size() / 2);
    if (!error.empty()) {
        b.head.flags |= LexFailed;
        b.head.error = b.put(error);
    }
    // Every word once. Token texts are interned, so equal words have equal ids.
    std::vector<std::pair<std::uint64_t, const std::string *>> words;
    words.reserve(tokens.size() / 2);
    auto add = [&](const Token &t) {
        if (word(t)) words.emplace_back(std::uint64_t(t.text.kind()) << 32 | t.text.literal(), &t.text.str());
    };
    std::set<std::pair<int, int>> literals; // Only needed when there are several views.
    for (const auto *view : views)
        for (const auto &t : *view) {
            add(t);
            if (t.string && !t.character && (views.size() == 1 || literals.emplace(t.line, t.column).second))
                b.literals.push_back({b.put(t.text.str()), t.line, t.column});
            if (!t.string && t.text == Tok::Macro) b.head.flags |= DefinesMacros;
        }
    for (const auto &t : branches.directives) add(t);
    std::sort(words.begin(), words.end());
    words.erase(std::unique(words.begin(), words.end(), [](const auto &a, const auto &c) { return a.first == c.first; }), words.end());
    for (const auto &w : words) {
        b.names.push_back(b.put(*w.second));
        b.nameHashes.push_back(hashText(*w.second));
    }
    std::sort(b.nameHashes.begin(), b.nameHashes.end());
    for (const auto &c : comments) b.comments.push_back({b.put(c.text), c.line, c.column});
    for (const auto &r : branches.regions)
        b.branches.push_back({b.put(r.condition), std::uint32_t(r.state), r.line, r.column, r.endLine, r.endColumn});

    if (error.empty()) {
        const Lines lines(text);
        std::set<std::string> names;
        for (const auto *view : views) duck::collectContainerNames(*view, names);
        for (const auto &name : names) b.containerNames.push_back(b.put(name));
        // A container around an #if is in every view, with other blocks in each perhaps.
        std::vector<duck::Fragment> fragments;
        for (const auto *view : views)
            for (auto &f : duck::collectFragments(*view)) {
                const auto same = std::find_if(fragments.begin(), fragments.end(), [&](const duck::Fragment &o) {
                    return view != &tokens && o.line == f.line && o.name == f.name && o.isEnum == f.isEnum;
                });
                if (same == fragments.end()) {
                    fragments.push_back(std::move(f));
                    continue;
                }
                same->endLine = std::max(same->endLine, f.endLine);
                for (const auto &block : f.blocks)
                    if (std::none_of(same->blocks.begin(), same->blocks.end(), [&](const duck::Block &o) { return o.kind == block.kind && o.line == block.line; }))
                        same->blocks.push_back(block);
            }
        if (views.size() > 1)
            std::stable_sort(fragments.begin(), fragments.end(), [](const duck::Fragment &a, const duck::Fragment &c) { return a.line < c.line; });
        for (const auto &f : fragments) {
            b.fragments.push_back({b.put(f.name), f.isEnum, f.line, f.endLine, lines.leadingComments(f.line),
                                   std::uint32_t(b.blocks.size()), std::uint32_t(f.blocks.size())});
            for (const auto &block : f.blocks) b.blocks.push_back({std::uint32_t(block.kind), block.line, block.endLine});
        }
    }
    return b.build();
}

Facts parsedFacts(const Facts &lexical, const std::string &text, const std::vector<const duck::Program *> &units, const std::string &error,
                  std::uint64_t environment) {
    FactsBuilder b;
    const auto *from = reinterpret_cast<const Facts::Head *>(lexical.bytes().data());
    b.head = *from;
    auto copy = [](auto &to, const auto &slice) { to.assign(slice.begin(), slice.end()); };
    copy(b.nameHashes, lexical.nameHashes), copy(b.names, lexical.names), copy(b.containerNames, lexical.containerNames);
    copy(b.fragments, lexical.fragments), copy(b.blocks, lexical.blocks);
    copy(b.literals, lexical.literals), copy(b.comments, lexical.comments), copy(b.branches, lexical.branches);
    b.pool.assign(lexical.text({0, from->poolSize}));
    b.head.environment = environment;
    b.head.flags = (b.head.flags | Parsed) & ~std::uint32_t(ParseFailed | ParsedPartly);
    b.head.statements = b.head.expressions = 0;
    b.head.error = b.put(error);
    if (!error.empty()) b.head.flags |= units.empty() ? ParseFailed : ParsedPartly;
    if (units.empty()) return b.build();

    static_assert(size_t(duck::StmtKind::PipeAssign) < 64 && size_t(duck::ExprKind::Move) < 64, "a bit for every kind");
    Walk walk;
    walk.onStmt = [&](const duck::Stmt &s) { b.head.statements |= std::uint64_t(1) << unsigned(s.kind); };
    walk.onExpr = [&](const duck::Expr &e) { b.head.expressions |= std::uint64_t(1) << unsigned(e.kind); };
    for (const auto *unit : units) walk.unit(*unit);

    const Lines lines(text);
    // What is outside the #if is in every unit.
    std::set<std::tuple<int, int, HitKind>> known;
    auto again = [&](int line, int column, HitKind kind) { return units.size() > 1 && !known.emplace(line, column, kind).second; };
    auto function = [&](const duck::Function &f) {
        const auto info = describe(f);
        const int line = f.name.line;
        if (again(line, f.name.column, info.kind)) return;
        b.declarations.push_back({b.put(info.display()), std::uint32_t(info.container.size()), std::uint32_t(info.kind), line,
                                  f.name.column, std::max(line, f.bodyClose.text.empty() ? line : f.bodyClose.line),
                                  lines.leadingComments(line)});
    };
    auto field = [&](HitKind kind, const Token &name, const std::string &container, const std::string &display) {
        const auto &t = written(name);
        if (again(t.line, t.column, kind)) return;
        b.declarations.push_back({b.put(display), std::uint32_t(container.size()), std::uint32_t(kind), t.line, t.column, t.line,
                                  t.line});
    };
    for (const auto *unit : units) {
        for (const auto &f : *unit)
            if (userFunction(f)) function(f);
        for (const auto &f : unit->tests) function(f);
        for (const auto &record : unit->records)
            for (const auto &f : record.fields)
                if (!f.parentView) {
                    const auto &container = record.name.text.str();
                    field(HitKind::Field, f.name, container, container + "." + f.name.text.str());
                }
        for (const auto &f : unit->statics) {
            const auto &name = f.name.text.str();
            const auto dot = name.rfind('.');
            field(HitKind::Static, f.name, dot == std::string::npos ? std::string() : name.substr(0, dot), name);
        }
    }
    return b.build();
}

const BranchFact *Facts::branchAt(int line, int column) const {
    for (const auto &b : branches)
        if (b.state != duck::Branch::On && std::tie(b.line, b.column) < std::tie(line, column) && std::tie(line, column) < std::tie(b.endLine, b.endColumn)) return &b;
    return nullptr;
}

bool mayBranch(std::string_view text) {
    for (size_t at = 0; (at = text.find('#', at)) != std::string_view::npos;) {
        at = text.find_first_not_of(" \t", at + 1);
        if (at == std::string_view::npos) return false;
        if (text.substr(at, 2) == "if" || text.substr(at, 6) == "define") return true;
    }
    return false;
}
} // namespace duckq
