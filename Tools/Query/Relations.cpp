#include "Relations.h"
#include "Workers.h"
#include <algorithm>
#include <ostream>
#include <set>
#include <sstream>
#include <tuple>

namespace duckq {
namespace {
constexpr LinkKinds Calls = bit(LinkKind::Call), Reads = bit(LinkKind::Read), Writes = bit(LinkKind::Write), Constructs = bit(LinkKind::Construct),
                    Overrides = bit(LinkKind::Override), Declares = bit(LinkKind::Declare), Parents = bit(LinkKind::Parent);

std::string counted(size_t n, const std::string &what) { return std::to_string(n) + " " + what + (n == 1 ? "" : "s"); }
// Whether it runs, so that it can be written with () and has callers.
bool callable(SymbolKind kind) {
    return kind == SymbolKind::Function || kind == SymbolKind::Method || kind == SymbolKind::Constructor || kind == SymbolKind::Destructor ||
           kind == SymbolKind::Indexer || kind == SymbolKind::Test || kind == SymbolKind::Macro;
}

// Builds that gave the same result, and what its files are in the index.
struct Unit {
    const CheckedBuild *build;
    std::vector<std::uint32_t> planned; // In Plan::builds.
    std::vector<size_t> files;          // By ModuleLinks::path; SIZE_MAX for one of no project.
    // Which of those are its own sources. Where others declare things is as
    // it was when this was checked: an edit that only moves lines there does
    // not check it again. Only a module's own lines are to be trusted.
    std::vector<char> own;
    bool declares(const Symbol &s) const { return s.file < own.size() && own[s.file]; }
    const ModuleLinks &links() const { return build->links; }
};
// One thing, in every unit that knows it.
struct Target {
    SymbolKind kind;
    std::string key, name, detail;
    size_t file = SIZE_MAX; // SIZE_MAX when it is declared outside the project.
    int line = 0, column = 0;
    bool sure = false;                                 // The place is from the module that declares it.
    std::set<size_t> declared;                         // The files it is declared in, for telling it from another of its name.
    std::vector<std::pair<size_t, std::uint32_t>> ids; // Unit and symbol.
};
struct Use {
    size_t target;
    size_t file;
    int line, column;
    LinkKinds kinds = 0;
    SymbolKind fromKind = SymbolKind::Builtin;
    std::string from;              // The declaration it is in, or empty.
    std::vector<size_t> units{};   // Where the link exists.
    std::string reason{};          // Why it is not certain, or empty.
    auto place() const { return std::tie(target, file, line, column); }
};

class Relations {
public:
    Relations(Model &model, Index &index, const std::vector<std::uint32_t> &builds) : model(model), index(index), plan(index.project()) {
        for (size_t i = 0; i < index.files.size(); ++i) fileAt.emplace(index.files[i].path, i);
        std::unordered_map<const CheckedBuild *, size_t> known;
        for (const auto i : builds) {
            const auto *build = &model.of(i);
            const auto [at, added] = known.emplace(build, units.size());
            if (added) {
                units.push_back({build, {}, {}, {}});
                const auto &sources = plan.sourceSets[plan.builds[i].sources];
                const std::set<std::uint32_t> own(sources.begin(), sources.end());
                for (size_t file = 0; file < build->links.fileCount(); ++file) {
                    const auto found = fileAt.find(std::string(build->links.path(file)));
                    units.back().files.push_back(found == fileAt.end() ? SIZE_MAX : found->second);
                    units.back().own.push_back(found != fileAt.end() && own.count(std::uint32_t(found->second)) != 0);
                }
            }
            units[at->second].planned.push_back(i);
        }
    }

    std::vector<Unit> units;

    size_t fileOf(const Unit &unit, std::uint32_t file) const { return file < unit.files.size() ? unit.files[file] : SIZE_MAX; }

    // ---- Symbols ----
    // Gathers the same symbol from all units, of those `some` gives for each
    // unit's links, sorted, that fit.
    template <class Some, class Fits> std::vector<Target> targets(Some some, Fits fits) const {
        std::vector<std::vector<std::uint32_t>> found(units.size());
        duck::parallelFor(units.size(), [&](size_t u) {
            for (const auto i : some(units[u].links()))
                if (fits(units[u], i)) found[u].push_back(i);
        });
        return gathered(found);
    }
    static std::vector<std::uint32_t> every(const ModuleLinks &links) {
        std::vector<std::uint32_t> all;
        for (std::uint32_t i = 1; i < links.allSymbols().size(); ++i) all.push_back(i);
        return all;
    }
    // The same for symbols already found, sorted, by unit.
    std::vector<Target> gathered(const std::vector<std::vector<std::uint32_t>> &found) const {
        std::vector<std::unordered_map<std::uint32_t, std::set<size_t>>> blocks(units.size()); // Of containers.
        duck::parallelFor(units.size(), [&](size_t u) {
            const auto &links = units[u].links();
            if (std::none_of(found[u].begin(), found[u].end(), [&](std::uint32_t i) { return links.symbol(i).kind == SymbolKind::Container; })) return;
            for (const auto i : found[u]) links.declarations(i, [&](const Link &link) { blocks[u][i].insert(fileOf(units[u], link.file)); });
        });
        std::vector<Target> all;
        std::multimap<std::pair<SymbolKind, std::string>, size_t> known;
        for (size_t u = 0; u < units.size(); ++u)
            for (const auto id : found[u]) {
                const auto &links = units[u].links();
                const auto &s = links.symbol(id);
                std::set<size_t> declared = blocks[u].count(id) ? blocks[u][id] : std::set<size_t>();
                const auto file = fileOf(units[u], s.file);
                if (file != SIZE_MAX) declared.insert(file);
                const std::pair<SymbolKind, std::string> key(s.kind, links.text(s.key));
                size_t at = SIZE_MAX;
                for (auto [one, end] = known.equal_range(key); one != end; ++one) {
                    auto &other = all[one->second];
                    // A block of it may be in a file only some builds have.
                    const bool same = declared.empty() || other.declared.empty() ||
                                      std::any_of(declared.begin(), declared.end(), [&](size_t f) { return other.declared.count(f) != 0; });
                    if (!same) continue;
                    at = one->second;
                    break;
                }
                if (at == SIZE_MAX) {
                    at = all.size();
                    known.emplace(key, at);
                    all.push_back({s.kind, key.second, std::string(links.text(s.name)), std::string(links.text(s.detail))});
                }
                auto &target = all[at];
                if (file != SIZE_MAX && (target.file == SIZE_MAX || (!target.sure && units[u].declares(s))))
                    target.file = file, target.line = s.line, target.column = s.column, target.sure = units[u].declares(s);
                if (target.detail.empty()) target.detail = links.text(s.detail);
                target.declared.insert(declared.begin(), declared.end());
                target.ids.emplace_back(u, id);
            }
        std::stable_sort(all.begin(), all.end(), [](const Target &a, const Target &b) { return std::tie(a.name, a.file, a.line) < std::tie(b.name, b.file, b.line); });
        return all;
    }
    // Those a name means: by its whole name when one has that, else by its
    // last parts, as everywhere else. `others` counts what was then left out.
    std::vector<Target> named(std::string name, size_t &others) const {
        const bool function = name.size() > 2 && name.compare(name.size() - 2, 2, "()") == 0;
        if (function) name.resize(name.size() - 2);
        const bool wild = name.find('*') != std::string::npos;
        const std::string last(lastPart(name));
        // Player() is its constructor, which its container has the name of.
        auto fits = [&](const Unit &unit, std::uint32_t i) {
            const auto &s = unit.links().symbol(i);
            if (!shared(s.kind) || s.kind == SymbolKind::AnyMethod || s.kind == SymbolKind::Script || (function && !callable(s.kind)) ||
                (!function && s.kind == SymbolKind::Constructor)) return false;
            auto written = unit.links().text(s.name);
            if (s.kind == SymbolKind::Constructor) {
                const std::string container(written.substr(0, written.rfind('.')));
                return nameMatches(name, container) || nameMatches(name, std::string(written));
            }
            return nameMatches(name, std::string(written));
        };
        auto all = wild ? targets(every, fits) : targets([&](const ModuleLinks &links) { return links.called(last); }, fits);
        const auto whole = std::stable_partition(all.begin(), all.end(), [&](const Target &t) { return t.name == name; });
        others = 0;
        if (!wild && whole != all.begin()) {
            others = size_t(all.end() - whole);
            all.erase(whole, all.end());
        }
        return all;
    }
    // What the name at a place in a file refers to. A column of 0 is for a
    // line with only one, or the declaration on it.
    std::vector<Target> at(const Place &place) {
        const auto file = duckq::fileOf(place, index);
        if (file == index.files.size()) throw std::runtime_error(place.written + " is not in this project");
        struct Name { int column; size_t unit; std::uint32_t symbol; bool declaration; };
        std::vector<Name> names;
        for (size_t u = 0; u < units.size(); ++u) {
            const auto &links = units[u].links();
            for (std::uint32_t f = 0; f < units[u].files.size(); ++f) {
                if (units[u].files[f] != file) continue;
                if (units[u].own[f])
                    for (const auto i : links.onLine(f, place.line)) names.push_back({links.symbol(i).column, u, i, true});
                links.linksOnLine(f, place.line, [&](const Link &link) {
                    if (link.to) names.push_back({link.column, u, link.to, false});
                });
            }
        }
        if (names.empty())
            throw std::runtime_error("the compiler knows no name at " + place.written + "; `duckq " + place.written.substr(0, place.written.rfind(".dk") + 3) + ":" +
                                     std::to_string(place.line) + "` shows the code there");
        std::stable_sort(names.begin(), names.end(), [](const Name &a, const Name &b) { return a.column < b.column; });
        auto textOf = [&](const Name &n) { return units[n.unit].links().text(units[n.unit].links().symbol(n.symbol).name); };
        int column = 0;
        if (place.column) {
            for (const auto &n : names)
                if (n.column <= place.column && place.column < n.column + int(lastPart(textOf(n)).size())) column = n.column;
            // A column in between, as of the dot, is not a name's.
            if (!column)
                throw std::runtime_error("no name is at column " + std::to_string(place.column) + " of that line; it has " + listed(names, textOf));
        } else {
            std::set<int> columns, declared;
            for (const auto &n : names) {
                columns.insert(n.column);
                if (n.declaration && shared(units[n.unit].links().symbol(n.symbol).kind)) declared.insert(n.column);
            }
            if (declared.size() == 1) column = *declared.begin();
            else if (columns.size() == 1) column = *columns.begin();
            else throw std::runtime_error("that line has several names; add a column: " + listed(names, textOf));
        }
        std::set<std::pair<size_t, std::uint32_t>> wanted;
        for (const auto &n : names)
            if (n.column == column) wanted.emplace(n.unit, n.symbol);
        // The same ones in the units that do not have this file.
        std::set<std::tuple<SymbolKind, std::string, size_t>> keys;
        std::set<std::string> called;
        for (const auto &[u, id] : wanted) {
            const auto &s = units[u].links().symbol(id);
            keys.emplace(s.kind, units[u].links().text(s.key), fileOf(units[u], s.file));
            called.emplace(lastPart(units[u].links().text(s.name)));
        }
        auto some = [&](const ModuleLinks &links) {
            std::set<std::uint32_t> ids;
            for (const auto &name : called)
                for (const auto i : links.called(name)) ids.insert(i);
            return ids;
        };
        return targets(some, [&](const Unit &unit, std::uint32_t i) {
            const auto &s = unit.links().symbol(i);
            for (const auto &[kind, key, from] : keys) {
                if (s.kind != kind || fileOf(unit, s.file) != from) continue;
                if (unit.links().text(s.key) == key) return true;
            }
            return false;
        });
    }

    // ---- Links ----
    void addUse(std::vector<Use> &to, size_t u, const Link &link, size_t target) const {
        const auto file = fileOf(units[u], link.file);
        if (file == SIZE_MAX) return;
        const auto &links = units[u].links();
        const auto &other = links.symbol(link.from);
        to.push_back({target, file, link.line, link.column, link.kinds, other.kind, std::string(links.text(other.name)), {u}});
    }
    // Every place that links to the targets, once.
    std::vector<Use> uses(const std::vector<Target> &targets, LinkKinds kinds) const {
        std::vector<std::vector<Use>> found(units.size());
        duck::parallelFor(units.size(), [&](size_t u) {
            const auto &links = units[u].links();
            std::map<std::uint32_t, size_t> wanted;
            for (size_t t = 0; t < targets.size(); ++t)
                for (const auto &[unit, id] : targets[t].ids)
                    if (unit == u) wanted[id] = t;
            for (const auto &[id, target] : wanted)
                links.linksTo(id, [&, target = target](const Link &link) {
                    if (link.kinds & kinds) addUse(found[u], u, link, target);
                });
        });
        std::vector<Use> all;
        for (auto &one : found) all.insert(all.end(), std::make_move_iterator(one.begin()), std::make_move_iterator(one.end()));
        return united(std::move(all));
    }
    // What code in the targets links to, with the places, whose target is then
    // a number in `to`.
    std::vector<Use> usedBy(const std::vector<Target> &targets, LinkKinds kinds, std::vector<Target> &to) const {
        std::vector<std::set<std::uint32_t>> inside(units.size());
        for (const auto &t : targets)
            for (const auto &[u, id] : t.ids) inside[u].insert(id);
        auto each = [&](size_t u, auto found) {
            for (const auto from : inside[u])
                units[u].links().linksFrom(from, [&](const Link &link) {
                    if (link.to && link.kinds & kinds) found(link);
                });
        };
        std::vector<std::vector<std::uint32_t>> reached(units.size());
        for (size_t u = 0; u < units.size(); ++u) {
            std::set<std::uint32_t> ids;
            each(u, [&](const Link &link) { ids.insert(link.to); });
            reached[u].assign(ids.begin(), ids.end());
        }
        to = gathered(reached);
        std::map<std::pair<size_t, std::uint32_t>, size_t> targetOf;
        for (size_t t = 0; t < to.size(); ++t)
            for (const auto &id : to[t].ids) targetOf.emplace(id, t);
        std::vector<Use> all;
        for (size_t u = 0; u < units.size(); ++u) each(u, [&](const Link &link) { addUse(all, u, link, targetOf.at({u, link.to})); });
        return united(std::move(all));
    }
    static std::vector<Use> united(std::vector<Use> all) {
        std::stable_sort(all.begin(), all.end(), [](const Use &a, const Use &b) { return a.place() < b.place(); });
        std::vector<Use> kept;
        for (auto &one : all) {
            if (!kept.empty() && kept.back().place() == one.place()) {
                auto &last = kept.back();
                last.kinds |= one.kinds;
                if (last.units.back() != one.units.back()) last.units.push_back(one.units.back());
                if (last.from.empty()) last.from = one.from, last.fromKind = one.fromKind;
                if (!one.reason.empty() && last.reason != one.reason) last.reason = one.reason;
            } else kept.push_back(std::move(one));
        }
        return kept;
    }
    // The methods these override, or with `down` those that override them, all the way.
    std::vector<Target> overrides(const std::vector<Target> &of, bool down) const {
        std::vector<std::vector<std::uint32_t>> ids(units.size());
        bool any = false;
        for (size_t u = 0; u < units.size(); ++u) {
            std::vector<std::uint32_t> left;
            for (const auto &t : of)
                for (const auto &[unit, id] : t.ids)
                    if (unit == u && t.kind == SymbolKind::Method) left.push_back(id);
            const std::set<std::uint32_t> first(left.begin(), left.end());
            auto reached = first;
            while (!left.empty()) {
                const auto method = left.back();
                left.pop_back();
                auto next = [&](const Link &link) {
                    const auto other = down ? link.from : link.to;
                    if (link.kinds & Overrides && reached.insert(other).second) left.push_back(other);
                };
                if (down) units[u].links().linksTo(method, next);
                else units[u].links().linksFrom(method, next);
            }
            for (const auto id : reached)
                if (!first.count(id)) ids[u].push_back(id), any = true;
        }
        return any ? gathered(ids) : std::vector<Target>();
    }

    // ---- What only the name tells ----
    // Every place in the searched files where a name is written and the
    // compiler has no answer, with the reason.
    std::vector<Use> unresolved(const std::string &name, const SearchOptions &search) {
        std::vector<size_t> files;
        Filter filter;
        filter.name(name);
        std::vector<char> inside(index.files.size(), !search.scope);
        if (search.scope)
            for (const auto &range : *search.scope) inside[range.file] = 1;
        for (size_t i = 0; i < index.files.size(); ++i)
            if (index.files[i].searched && inside[i] && index.mayMatch(i, filter)) files.push_back(i);
        index.need(files, Index::Level::Tokens);

        // The places of its declarations, locals' too.
        std::set<std::tuple<size_t, int, int>> declared;
        for (const auto &unit : units) {
            const auto &links = unit.links();
            for (const auto i : links.called(name))
                if (const auto &s = links.symbol(i); unit.declares(s)) declared.emplace(fileOf(unit, s.file), s.line, s.column);
        }
        std::vector<std::vector<Use>> found(files.size());
        duck::parallelFor(files.size(), [&](size_t k) {
            const auto file = files[k];
            std::vector<std::pair<const ModuleLinks *, std::uint32_t>> known; // The units that have it.
            for (const auto &unit : units)
                for (std::uint32_t i = 0; i < unit.files.size(); ++i)
                    if (unit.files[i] == file) known.emplace_back(&unit.links(), i);
            std::set<std::pair<int, int>> seen;
            for (const auto &tokens : index.files[file].tokens)
                for (size_t i = 0; i < tokens.size(); ++i) {
                    const auto &t = tokens[i];
                    if (t.origin || !word(t) || t.text != name || declared.count({file, t.line, t.column}) || !seen.emplace(t.line, t.column).second) continue;
                    // T.IsTrue(...): an assertion, whatever else is called that.
                    if (i > 1 && tokens[i - 1].text == duck::Tok::Dot && tokens[i - 2].text.str() == "T") continue;
                    const bool linked = std::any_of(known.begin(), known.end(), [&](const auto &one) { return one.first->linked(one.second, t.line, t.column); });
                    if (!linked) found[k].push_back({0, file, t.line, t.column, 0, SymbolKind::Builtin, {}, {}, reasonAt(file, t.line, t.column)});
                }
            std::sort(found[k].begin(), found[k].end(), [](const Use &a, const Use &b) { return a.place() < b.place(); });
        });
        std::vector<Use> all;
        for (auto &one : found) all.insert(all.end(), std::make_move_iterator(one.begin()), std::make_move_iterator(one.end()));
        for (auto &use : all)
            if (const auto *d = functionAt(index.files[use.file].facts, use.line)) use.from = index.files[use.file].facts.text(d->name);
        return all;
    }

    // ---- For people ----
    // The builds that have the file and not the link, when there are such:
    // then those that have it are worth naming.
    std::string onlyIn(const Use &use) const {
        if (use.units.empty()) return {};
        bool missing = false;
        for (size_t u = 0; u < units.size() && !missing; ++u) {
            if (std::find(use.units.begin(), use.units.end(), u) != use.units.end() || !units[u].links().known()) continue;
            const auto &sources = plan.sourceSets[plan.builds[units[u].planned.front()].sources];
            missing = std::find(sources.begin(), sources.end(), std::uint32_t(use.file)) != sources.end();
        }
        if (!missing) return {};
        std::set<std::string> projects;
        for (const auto u : use.units)
            for (const auto i : units[u].planned) projects.insert(fs::u8path(plan.projects[plan.builds[i].project].path).filename().u8string());
        std::string text;
        for (const auto &project : projects) text += (text.empty() ? "only in " : ", ") + project;
        return text;
    }
    // "3 functions with errors, 1 module with errors in its declarations".
    std::string gaps() const {
        std::set<std::pair<size_t, int>> failed;
        std::set<std::string> modules;
        for (const auto &unit : units) {
            const auto &links = unit.links();
            if (!links.known() || unit.build->broken || unit.build->unsure)
                for (const auto i : unit.planned) modules.insert(plan.builds[i].module);
            for (const auto id : links.failures()) failed.emplace(fileOf(unit, links.symbol(id).file), links.symbol(id).line);
        }
        std::string text;
        if (!failed.empty()) text = counted(failed.size(), "function") + (failed.size() == 1 ? " has errors" : " have errors");
        if (!modules.empty()) {
            text += text.empty() ? "" : ", ";
            text += counted(modules.size(), "module") + (modules.size() == 1 ? " has" : " have") + " errors in declarations or files (";
            size_t shown = 0;
            for (const auto &module : modules) text += (shown++ ? ", " : "") + module;
            text += ")";
        }
        return text;
    }
    // Whether the symbol is a local somewhere, for a name that is nothing else.
    size_t localsCalled(const std::string &name, std::string &example) const {
        std::set<std::tuple<size_t, int, int>> places;
        for (const auto &unit : units)
            for (const auto i : unit.links().called(name))
                if (const auto &s = unit.links().symbol(i); (s.kind == SymbolKind::Local || s.kind == SymbolKind::Parameter) && unit.links().text(s.name) == name)
                    if (const auto file = fileOf(unit, s.file); file != SIZE_MAX) places.emplace(file, s.line, s.column);
        if (!places.empty()) {
            const auto &[file, line, column] = *places.begin();
            example = index.files[file].display + ":" + std::to_string(line) + ":" + std::to_string(column);
        }
        return places.size();
    }

private:
    Model &model;
    Index &index;
    const Plan &plan;
    std::unordered_map<std::string, size_t> fileAt;

    template <class Names, class Text> static std::string listed(const Names &names, Text textOf) {
        std::string text;
        int last = 0;
        for (const auto &n : names) {
            if (n.column == last) continue;
            last = n.column;
            text += (text.empty() ? "" : ", ") + std::string(lastPart(textOf(n))) + " at " + std::to_string(n.column);
        }
        return text;
    }
    std::string reasonAt(size_t file, int line, int column) const {
        const auto &facts = index.files[file].facts;
        if (facts.has(LexFailed) || facts.has(ParseFailed)) return "the file does not parse";
        if (const auto *branch = facts.branchAt(line, column); branch && branch->state == duck::Branch::Off) return "not compiled here";
        bool listed = false, sound = false;
        const auto *d = functionAt(facts, line);
        for (const auto &unit : units) {
            const auto &sources = plan.sourceSets[plan.builds[unit.planned.front()].sources];
            if (std::find(sources.begin(), sources.end(), std::uint32_t(file)) == sources.end()) continue;
            listed = true;
            const auto &links = unit.links();
            if (!links.known() || unit.build->unsure) continue;
            sound = true;
            for (const auto id : links.failures()) {
                const auto &s = links.symbol(id);
                if (d && s.line == d->line && fileOf(unit, s.file) == file) return "in a function with errors";
            }
        }
        if (!listed) return "in no module that was checked";
        if (!sound) return "its module has errors in declarations or files";
        if (facts.has(DefinesMacros) && !d) return "in a macro";
        if (facts.branchAt(line, column)) return "not compiled here";
        return "the compiler gives no answer";
    }
};

// ---- Printing ----
const char *nameOfKind(SymbolKind kind) { return word(kind); }

HitKind hitKind(SymbolKind kind) {
    switch (kind) {
    case SymbolKind::Container: return HitKind::Container;
    case SymbolKind::Enum: return HitKind::Enum;
    case SymbolKind::Field: return HitKind::Field;
    case SymbolKind::Static: return HitKind::Static;
    case SymbolKind::Property: return HitKind::Property;
    case SymbolKind::Function: return HitKind::Function;
    case SymbolKind::Method: return HitKind::Method;
    case SymbolKind::Constructor: return HitKind::Constructor;
    case SymbolKind::Destructor: return HitKind::Destructor;
    case SymbolKind::Indexer: return HitKind::Indexer;
    case SymbolKind::Test: return HitKind::Test;
    default: return HitKind::Use;
    }
}
// "method Player.Update  void Player.Update(float dt)", without saying a name twice.
std::string described(const Target &t) {
    std::string text = std::string(nameOfKind(t.kind)) + " ";
    if (t.detail.find(t.name + "(") != std::string::npos) return text + t.detail;
    if (t.kind == SymbolKind::Container) return text + t.name + t.detail;
    if (t.kind == SymbolKind::EnumMember) return text + t.name + (t.detail.empty() ? "" : " = " + t.detail);
    return text + t.name + (t.detail.empty() ? "" : "  " + t.detail);
}
std::string declaredAt(const Target &t, const Index &index) {
    return t.file == SIZE_MAX ? std::string() : index.files[t.file].display + ":" + std::to_string(t.line);
}
std::string trimmed(const std::string &text) {
    const auto first = text.find_first_not_of(" \t");
    return first == std::string::npos ? std::string() : text.substr(first);
}
// One-line hits as everywhere else, for the scopes and for -r.
Hit hitOf(const Use &use) { return {HitKind::Use, use.file, use.line, use.column, use.line, use.line, false, {}}; }

// "88, 92": each line once.
void addLine(std::string &lines, int &last, int line) {
    if (line == last) return;
    lines += (lines.empty() ? "" : ", ") + std::to_string(line);
    last = line;
}

class Answer {
public:
    Relations &relations;
    Index &index;
    const SearchOptions &search;
    const OutputOptions &output;
    std::ostream &out, &error;
    size_t hidden = 0; // Uses in projects that are not searched.
    bool first = true; // Of the JSON list.

    void keep(std::vector<Use> &uses, bool countHidden) {
        uses.erase(std::remove_if(uses.begin(), uses.end(), [&](const Use &use) {
            if (index.files[use.file].searched) return false;
            hidden += countHidden;
            return true;
        }), uses.end());
        if (!search.scope && !search.excluded) return;
        std::vector<Hit> hits;
        for (const auto &use : uses) hits.push_back(hitOf(use));
        keepScope(hits, search);
        std::set<std::tuple<size_t, int, int>> left;
        for (const auto &h : hits) left.emplace(h.file, h.line, h.column);
        uses.erase(std::remove_if(uses.begin(), uses.end(), [&](const Use &u) { return !left.count({u.file, u.line, u.column}); }), uses.end());
    }
    // "  Game/Player.dk:15:9: write  Health = 5  (in Player.Update)"
    void line(const Use &use) {
        OutputOptions plain = output;
        plain.json = plain.count = false;
        std::ostringstream text;
        print(text, {hitOf(use)}, index, plain);
        auto shown = text.str();
        const auto start = index.files[use.file].display + ":" + std::to_string(use.line) + ":" + std::to_string(use.column) + ": ";
        const auto at = shown.find(start);
        if (at == std::string::npos) return;
        const auto end = shown.find('\n', at);
        const auto only = relations.onlyIn(use);
        if (!use.from.empty() || !only.empty())
            shown.insert(end, "  (" + (use.from.empty() ? "" : "in " + use.from) + (use.from.empty() || only.empty() ? "" : "; ") + only + ")");
        if (use.kinds) shown.insert(at + start.size(), words(use.kinds) + "  ");
        out << (output.context ? "" : "  ") << shown << (output.context ? "--\n" : "");
    }
    // Functions that hold the uses, one line each, as a search shows a
    // function of which it found parts: piped on, all of it is meant.
    void holders(const std::vector<const Use *> &uses) {
        for (size_t i = 0; i < uses.size();) {
            const auto &use = *uses[i];
            index.need({use.file}, Index::Level::Declarations);
            const auto &facts = index.files[use.file].facts;
            const auto *d = functionAt(facts, use.line);
            if (!d) {
                line(use);
                ++i;
                continue;
            }
            std::string lines;
            for (int last = 0; i < uses.size() && uses[i]->file == use.file && functionAt(facts, uses[i]->line) == d; ++i)
                addLine(lines, last, uses[i]->line);
            out << "  " << index.files[use.file].display << ':' << d->line << ": " << kindWord(HitKind(d->kind)) << ' ' << facts.text(d->name) << "  at " << lines;
            if (const auto only = relations.onlyIn(use); !only.empty()) out << ", " << only;
            out << " (" << d->firstLine << '-' << std::max(d->line, d->endLine) << ")\n";
        }
    }
    void json(const std::string &entry) {
        out << (first ? "[\n " : ",\n ") << entry;
        first = false;
    }
    std::string json(const Use &use, const Target *target) {
        std::string text = std::string("{\"certain\": ") + (use.reason.empty() ? "true" : "false");
        if (!use.reason.empty()) text += ", \"reason\": " + jsonString(use.reason);
        text += ", \"uses\": [";
        for (unsigned i = 0, n = 0; i < unsigned(LinkKind::Count); ++i)
            if (use.kinds >> i & 1) text += (n++ ? ", " : "") + jsonString(word(LinkKind(i)));
        text += "]";
        if (target) text += ", \"of\": " + json(*target) + "}";
        if (!use.from.empty()) text += ", \"in\": " + jsonString(use.from);
        if (const auto only = relations.onlyIn(use); !only.empty()) text += ", \"onlyIn\": " + jsonString(only.substr(8));
        return text + ", \"file\": " + jsonString(index.files[use.file].display) + ", \"line\": " + std::to_string(use.line) + ", \"column\": " + std::to_string(use.column) +
               ", \"text\": " + jsonString(trimmed(index.lineText(use.file, use.line))) + "}";
    }
    // Without its last brace, so that more can follow.
    std::string json(const Target &t) {
        std::string text = "{\"kind\": " + jsonString(nameOfKind(t.kind)) + ", \"name\": " + jsonString(t.name);
        if (!t.detail.empty()) text += ", \"type\": " + jsonString(t.detail);
        if (t.file != SIZE_MAX)
            text += ", \"file\": " + jsonString(index.files[t.file].display) + ", \"line\": " + std::to_string(t.line) + ", \"column\": " + std::to_string(t.column);
        return text;
    }
    void heading(const Target &t, const std::string &indent = {}, const std::string &more = {}) {
        out << indent;
        if (t.file != SIZE_MAX) out << declaredAt(t, index) << ": ";
        out << described(t) << more << '\n';
    }
    // Each reason once, over the places it is about.
    void maybes(const std::vector<Use> &uses, bool functions) {
        std::map<std::string, std::vector<const Use *>> byReason;
        for (const auto &use : uses) byReason[use.reason].push_back(&use);
        for (const auto &[reason, places] : byReason) {
            out << "maybe, " << reason << ":\n";
            if (functions) holders(places);
            else
                for (const auto *use : places) line(*use);
        }
    }
};

// "2 write, 5 read" of the uses.
std::string tally(const std::vector<Use> &uses) {
    std::string text;
    for (unsigned i = 0; i < unsigned(LinkKind::Count); ++i) {
        const auto n = std::count_if(uses.begin(), uses.end(), [&](const Use &u) { return (u.kinds >> i & 1) != 0; });
        if (n) text += (text.empty() ? "" : ", ") + std::to_string(n) + " " + word(LinkKind(i));
    }
    return text;
}
// Calls that may end up in these methods without naming them: of a method
// they override, and `x..Name()`.
std::vector<Use> indirectCalls(const Relations &relations, const std::vector<Target> &targets) {
    std::vector<Use> all;
    auto add = [&](std::vector<Use> uses, size_t target, const std::string &reason) {
        for (auto &use : uses) {
            if (use.kinds & DirectCall) continue;
            use.target = target, use.reason = reason;
            all.push_back(std::move(use));
        }
    };
    for (size_t t = 0; t < targets.size(); ++t) {
        if (targets[t].kind != SymbolKind::Method) continue;
        for (const auto &base : relations.overrides({targets[t]}, false)) add(relations.uses({base}, Calls), t, "a call of " + base.name + ", which it overrides");
        const std::string name(lastPart(targets[t].name));
        add(relations.uses(relations.targets([&](const ModuleLinks &links) { return links.called(name); }, [&](const Unit &unit, std::uint32_t i) {
            const auto &s = unit.links().symbol(i);
            return s.kind == SymbolKind::AnyMethod && unit.links().text(s.key) == name;
        }), Calls), t, "a call of any method named " + name);
    }
    return Relations::united(std::move(all));
}

std::string namesOf(const std::vector<Target> &targets) {
    std::string text;
    for (const auto &t : targets) text += (text.empty() ? "" : ", ") + t.name;
    return text;
}
// The parents of a container, as it lists them.
std::vector<Target> parentsOf(const Relations &relations, const Target &target) {
    std::vector<Target> to, parents;
    auto uses = relations.usedBy({target}, Parents, to);
    std::stable_sort(uses.begin(), uses.end(), [](const Use &a, const Use &b) { return std::tie(a.file, a.line, a.column) < std::tie(b.file, b.line, b.column); });
    std::set<size_t> listed;
    for (const auto &use : uses)
        if (listed.insert(use.target).second) parents.push_back(to[use.target]);
    return parents;
}
// A container and all it inherits from, in the order the compiler looks for a
// member: itself, then each parent left to right, depth first.
std::vector<Target> lineage(const Relations &relations, const Target &container) {
    std::vector<Target> line;
    std::function<void(const Target &)> add = [&](const Target &one) {
        if (std::any_of(line.begin(), line.end(), [&](const Target &t) { return t.name == one.name && t.file == one.file; })) return;
        line.push_back(one);
        for (const auto &parent : parentsOf(relations, one)) add(parent);
    };
    add(container);
    return line;
}
// What a container itself declares, in the order of the code.
std::vector<Target> membersOf(const Relations &relations, const Target &owner) {
    auto members = relations.targets([&](const ModuleLinks &links) { return links.inside(owner.name); }, [&](const Unit &unit, std::uint32_t id) {
        const auto &s = unit.links().symbol(id);
        if (!shared(s.kind) || s.kind == SymbolKind::AnyMethod || s.kind == SymbolKind::Script || s.kind == SymbolKind::Macro) return false;
        const auto name = unit.links().text(s.name);
        if (name.size() <= owner.name.size() || name.compare(0, owner.name.size(), owner.name) != 0 || name[owner.name.size()] != '.' ||
            name.find('.', owner.name.size() + 1) != std::string_view::npos) return false;
        const size_t u = size_t(&unit - relations.units.data());
        return std::any_of(owner.ids.begin(), owner.ids.end(), [&](const auto &own) { return own.first == u; });
    });
    std::stable_sort(members.begin(), members.end(), [](const Target &a, const Target &b) { return std::tie(a.file, a.line, a.column) < std::tie(b.file, b.line, b.column); });
    return members;
}
bool inheritable(SymbolKind kind) {
    return kind != SymbolKind::Constructor && kind != SymbolKind::Destructor && kind != SymbolKind::Test && kind != SymbolKind::Container && kind != SymbolKind::Enum;
}
// What a name like Kid.Get means when Kid only inherits it.
std::vector<Target> inherited(const Relations &relations, std::string name) {
    const bool function = name.size() > 2 && name.compare(name.size() - 2, 2, "()") == 0;
    if (function) name.resize(name.size() - 2);
    const auto dot = name.rfind('.');
    if (dot == std::string::npos || !dot) return {};
    const auto last = name.substr(dot + 1);
    size_t others = 0;
    std::vector<Target> found;
    for (const auto &container : relations.named(name.substr(0, dot), others)) {
        if (container.kind != SymbolKind::Container) continue;
        std::set<std::string> seen; // The first one of a name hides the rest.
        for (const auto &owner : lineage(relations, container)) {
            std::set<std::string> here;
            for (auto &member : membersOf(relations, owner)) {
                const std::string own(lastPart(member.name));
                if (!inheritable(member.kind) || (function && !callable(member.kind)) || seen.count(own) || !nameMatches(last, own)) continue;
                here.insert(own);
                if (std::none_of(found.begin(), found.end(), [&](const Target &t) { return t.ids == member.ids; })) found.push_back(std::move(member));
            }
            seen.insert(here.begin(), here.end());
        }
    }
    return found;
}

struct Asked {
    std::string written;
    std::string name;            // Its last part, to look for without the compiler.
    std::vector<Target> targets;
    std::string note;
};
Asked ask(const std::string &written, Relation relation, Relations &relations, const fs::path &workingFolder, Index &index) {
    Asked one{written, {}, {}, {}};
    if (const auto place = Place::parse(written, workingFolder)) {
        if (place->kind != Place::Kind::Line)
            throw std::runtime_error("write the place of a name as " + written.substr(0, written.rfind(".dk") + 3) + ":<line>:<column>");
        one.targets = relations.at(located({*place}, index).front());
        if (!one.targets.empty()) one.name = lastPart(one.targets.front().name);
        return one;
    }
    const auto open = written.find('(');
    if (written.empty() || written.find_first_of(" ,;=<>\"{}[]/") != std::string::npos || (open != std::string::npos && written.substr(open) != "()"))
        throw std::runtime_error(std::string("`") + relationWord(relation) + "` takes a name, as Player, Player.Health or Spawn(), or a place, as Player.dk:88:14; not " + written);
    size_t others = 0;
    one.targets = relations.named(written, others);
    if (others) one.note = counted(others, "other name") + (others == 1 ? " ends" : " end") + " in ." + written + "; write more of one, as Player.Health, to ask about it";
    one.name = lastPart(written.substr(0, open));
    if (one.targets.empty() && !(one.targets = inherited(relations, written)).empty()) one.note = written + " is inherited: " + namesOf(one.targets);
    return one;
}

// Says so, and what has the last part of the name: Console.AddLine may be
// meant for HellfeatherConsole.AddLine.
void undeclared(Answer &answer, const Asked &one) {
    constexpr size_t Most = 5;
    answer.error << "duckq: " << one.written << " is not declared in the code that was checked";
    if (one.written.find('.') == std::string::npos || one.name.empty()) return;
    size_t others = 0;
    const auto like = answer.relations.named(one.name, others);
    if (like.empty()) return;
    answer.error << "; there is ";
    for (size_t i = 0; i < std::min(like.size(), Most); ++i) answer.error << (i ? ", " : "") << like[i].name;
    if (like.size() > Most) answer.error << " and " << like.size() - Most << " more";
}

// uses and callers.
size_t answerUses(Answer &answer, const Asked &one, LinkKinds kinds, bool callers, bool exactOnly, std::vector<Hit> *read, size_t &maybeCount) {
    auto &relations = answer.relations;
    auto exact = relations.uses(one.targets, callers ? ~Declares : kinds);
    if (callers) // A property runs when it is read or written.
        exact.erase(std::remove_if(exact.begin(), exact.end(), [&](const Use &u) {
            return !(u.kinds & (one.targets[u.target].kind == SymbolKind::Property ? Calls | Reads | Writes : Calls | Constructs));
        }), exact.end());
    std::vector<Use> maybe;
    if (!exactOnly) {
        if (kinds & Calls) maybe = indirectCalls(relations, one.targets);
        // Locals are not searched for by name: no other function can mean one.
        const bool own = !one.targets.empty() && !shared(one.targets.front().kind);
        if (one.name.find('*') == std::string::npos && !own) {
            auto more = relations.unresolved(one.name, answer.search);
            maybe.insert(maybe.end(), std::make_move_iterator(more.begin()), std::make_move_iterator(more.end()));
        }
    }
    answer.keep(exact, true);
    answer.keep(maybe, false);
    maybeCount += maybe.size();
    if (one.targets.empty()) {
        undeclared(answer, one);
        std::string example;
        if (const auto n = relations.localsCalled(one.written, example))
            answer.error << ", except as " << counted(n, "local") << "; ask for one by its place, such as " << example;
        answer.error << (maybe.empty() ? "\n" : ". Found by name only:\n");
    }
    if (read) {
        for (const auto *uses : {&exact, &maybe})
            for (const auto &use : *uses) read->push_back(hitOf(use));
    } else if (answer.output.count) {
    } else if (answer.output.json) {
        for (const auto *uses : {&exact, &maybe})
            for (const auto &use : *uses) answer.json(answer.json(use, use.units.empty() ? nullptr : &one.targets[use.target]));
    } else {
        for (size_t t = 0; t < one.targets.size(); ++t) {
            answer.heading(one.targets[t]);
            std::vector<const Use *> own;
            for (const auto &use : exact)
                if (use.target == t) own.push_back(&use);
            if (callers) answer.holders(own);
            else
                for (const auto *use : own) answer.line(*use);
        }
        answer.maybes(maybe, callers);
    }
    if (!answer.output.json && !one.targets.empty()) {
        answer.error << "duckq: " << one.written << ": " << counted(exact.size(), callers ? "call" : "use");
        if (!exact.empty() && !callers) answer.error << " (" << tally(exact) << ")";
        if (!maybe.empty()) answer.error << ", and " << maybe.size() << " maybe";
        answer.error << '\n';
    }
    return exact.size();
}

size_t answerCalls(Answer &answer, const Asked &one, bool exactOnly, std::vector<Hit> *read, size_t &maybeCount) {
    auto &relations = answer.relations;
    if (one.targets.empty()) {
        undeclared(answer, one);
        answer.error << '\n';
        return 0;
    }
    std::vector<Target> to;
    auto uses = relations.usedBy(one.targets, Calls | Constructs | Reads | Writes, to);
    uses.erase(std::remove_if(uses.begin(), uses.end(), [&](const Use &u) {
        const auto &t = to[u.target];
        if (t.kind == SymbolKind::Property) return false;
        if (!(u.kinds & (Calls | Constructs))) return true;
        // X(...) runs X's constructor, when it has one to show.
        return t.kind == SymbolKind::Container && std::any_of(uses.begin(), uses.end(), [&](const Use &other) {
            return to[other.target].kind == SymbolKind::Constructor && std::tie(other.file, other.line, other.column) == std::tie(u.file, u.line, u.column);
        });
    }), uses.end());
    answer.keep(uses, true);
    size_t count = 0;
    if (!read && !answer.output.json && !answer.output.count)
        for (const auto &target : one.targets) answer.heading(target);
    for (size_t t = 0; t < to.size(); ++t) {
        std::string lines;
        int last = 0;
        for (const auto &use : uses) {
            if (use.target != t) continue;
            if (read) read->push_back(hitOf(use));
            addLine(lines, last, use.line);
        }
        if (!last) continue;
        ++count;
        std::vector<Target> instead;
        const bool direct = std::all_of(uses.begin(), uses.end(), [&](const Use &use) { return use.target != t || use.kinds & DirectCall; });
        if (!exactOnly && !direct) instead = relations.overrides({to[t]}, true);
        maybeCount += instead.size();
        if (read || answer.output.count) continue;
        if (answer.output.json) {
            answer.json(answer.json(to[t]) + ", \"certain\": true, \"at\": [" + lines + "]}");
            for (const auto &target : instead) answer.json(answer.json(target) + ", \"certain\": false, \"reason\": " + jsonString("it overrides " + to[t].name) + ", \"at\": [" + lines + "]}");
            continue;
        }
        answer.heading(to[t], "  ", "  at " + lines);
        for (const auto &target : instead) answer.heading(target, "    maybe instead: ");
    }
    if (!answer.output.json)
        answer.error << "duckq: " << one.written << " calls " << counted(count, "declaration") << (count ? "" : " of the program") << '\n';
    return count;
}

std::vector<std::string> commentAbove(const Target &t, Index &index) {
    std::vector<std::string> lines;
    for (int line = t.line - 1; line > 0; --line) {
        const auto text = trimmed(index.lineText(t.file, line));
        if (text.compare(0, 2, "//") != 0) break;
        lines.insert(lines.begin(), text);
    }
    return lines;
}
size_t answerWhat(Answer &answer, const Asked &one) {
    auto &relations = answer.relations;
    if (one.targets.empty()) {
        undeclared(answer, one);
        answer.error << "; `duckq uses " << one.written << "` looks for it by name\n";
        return 0;
    }
    for (const auto &t : one.targets) {
        const auto uses = relations.uses({t}, ~Declares);
        std::set<std::string> holders;
        std::set<size_t> files;
        for (const auto &use : uses) holders.insert(use.from), files.insert(use.file);
        const auto comment = t.file == SIZE_MAX || !shared(t.kind) ? std::vector<std::string>() : commentAbove(t, answer.index);
        const auto indirect = indirectCalls(relations, {t});
        const auto above = relations.overrides({t}, false), below = relations.overrides({t}, true);
        if (answer.output.json) {
            std::string text = answer.json(t), joined;
            for (const auto &line : comment) joined += (joined.empty() ? "" : "\n") + line;
            if (!joined.empty()) text += ", \"comment\": " + jsonString(joined);
            if (t.file != SIZE_MAX) text += ", \"module\": " + jsonString(answer.index.files[t.file].module);
            if (!above.empty()) text += ", \"overrides\": " + jsonString(namesOf(above));
            if (!below.empty()) text += ", \"overriddenBy\": " + jsonString(namesOf(below));
            text += ", \"uses\": {";
            for (unsigned i = 0, n = 0; i < unsigned(LinkKind::Count); ++i)
                if (const auto c = std::count_if(uses.begin(), uses.end(), [&](const Use &u) { return (u.kinds >> i & 1) != 0; }))
                    text += (n++ ? ", " : "") + jsonString(word(LinkKind(i))) + ": " + std::to_string(c);
            answer.json(text + "}, \"maybe\": " + std::to_string(indirect.size()) + ", \"places\": " + std::to_string(uses.size()) + "}");
            continue;
        }
        answer.heading(t);
        for (const auto &line : comment) answer.out << "  " << line << '\n';
        if (t.file != SIZE_MAX && !answer.index.files[t.file].module.empty()) answer.out << "  module " << answer.index.files[t.file].module << '\n';
        if (!above.empty()) answer.out << "  overrides " << namesOf(above) << '\n';
        if (!below.empty()) answer.out << "  overridden by " << namesOf(below) << '\n';
        answer.out << "  " << counted(uses.size(), "use");
        if (!uses.empty()) answer.out << ": " << tally(uses) << "; in " << counted(holders.size(), "declaration") << " and " << counted(files.size(), "file");
        if (!indirect.empty()) answer.out << "; and maybe " << counted(indirect.size(), "call") << " that can reach it, which `duckq callers " << t.name << "()` shows";
        answer.out << '\n';
    }
    return one.targets.size();
}

size_t answerMembers(Answer &answer, const Asked &one) {
    auto &relations = answer.relations;
    if (one.targets.empty()) {
        undeclared(answer, one);
        answer.error << '\n';
    }
    size_t count = 0;
    for (const auto &asked : one.targets) {
        const auto line = lineage(relations, asked);
        std::set<std::string> seen;
        for (size_t i = 0; i < line.size(); ++i) {
            const auto &owner = line[i];
            const auto members = membersOf(relations, owner);
            const bool inherited = i != 0;
            if (!answer.output.json && !answer.output.count) answer.heading(owner, {}, inherited ? "  (inherited by " + asked.name + ")" : "");
            for (const auto &member : members) {
                // Constructors and tests are not passed on.
                if (inherited && !inheritable(member.kind)) continue;
                const std::string name(lastPart(member.name));
                const bool hidden = inherited && seen.count(name) != 0;
                if (member.kind != SymbolKind::Constructor) seen.insert(name);
                ++count;
                if (answer.output.count) continue;
                if (answer.output.json) answer.json(answer.json(member) + ", \"inherited\": " + (inherited ? "true" : "false") + (hidden ? ", \"overridden\": true}" : "}"));
                else answer.heading(member, "  ", hidden ? "  (overridden)" : "");
            }
        }
    }
    return count;
}
} // namespace

RelationAnswer relate(const Request &request, const fs::path &workingFolder, Model &model, Index &index, const RelationOptions &options,
                      const SearchOptions &search, const OutputOptions &output, bool read, std::ostream &out, std::ostream &error) {
    const auto builds = model.chosen(options.target);
    model.check(builds);
    Relations relations(model, index, builds);
    Answer answer{relations, index, search, output, out, error};
    index.phase("prepare the links");
    RelationAnswer result;
    const auto relation = request.relation;
    const bool calls = relation == Relation::Calls, callers = relation == Relation::Callers;
    size_t exact = 0, maybe = 0;
    for (const auto &written : request.queries) {
        auto one = ask(written, relation, relations, workingFolder, index);
        index.phase("find the name");
        if (callers || calls || relation == Relation::Members) {
            auto fits = [&](const Target &t) {
                if (relation == Relation::Members) return t.kind == SymbolKind::Container || t.kind == SymbolKind::Enum;
                if (callable(t.kind) || t.kind == SymbolKind::Property) return true;
                return callers && t.kind != SymbolKind::Enum && t.kind != SymbolKind::EnumMember; // A field or local may hold a function.
            };
            if (!one.targets.empty() && std::none_of(one.targets.begin(), one.targets.end(), fits))
                throw std::runtime_error(written + " is " + described(one.targets.front()) + ", which has no " + relationWord(relation) + "; `duckq uses " + written +
                                         "` shows where it is used");
            one.targets.erase(std::remove_if(one.targets.begin(), one.targets.end(), [&](const Target &t) { return !fits(t); }), one.targets.end());
        }
        if (!one.note.empty()) error << "duckq: note: " << one.note << '\n';
        auto *hits = read ? &result.hits : nullptr;
        switch (relation) {
        case Relation::Uses:
        case Relation::Callers: exact += answerUses(answer, one, callers ? Calls | Constructs : request.kinds ? request.kinds : ~Declares, callers, options.exact, hits, maybe); break;
        case Relation::Calls: exact += answerCalls(answer, one, options.exact, hits, maybe); break;
        case Relation::What: exact += answerWhat(answer, one); break;
        case Relation::Members: exact += answerMembers(answer, one); break;
        case Relation::None: break;
        }
    }
    if (output.count && !read) out << exact << '\n';
    else if (output.json && !read) out << (answer.first ? "[]\n" : "\n]\n");
    if (answer.hidden) error << "duckq: note: " << answer.hidden << " more in referenced projects; --refs shows them\n";
    if (builds.empty()) error << "duckq: note: nothing was checked, as no .dkp project here says which files belong together; only names were searched for\n";
    if (const auto gaps = relations.gaps(); !gaps.empty()) error << "duckq: note: " << gaps << ", so links may be missing; `duckq check` shows the errors\n";
    result.status = exact + maybe ? 0 : 1;
    return result;
}
} // namespace duckq
