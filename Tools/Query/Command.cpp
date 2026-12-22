#include "Command.h"
#include "Check.h"
#include "Output.h"
#include "Hints.h"
#include "Read.h"
#include "Relations.h"
#include "Request.h"
#include <algorithm>
#include <cstdlib>
#include <ostream>
#include <sstream>
#include <tuple>

namespace duckq {
namespace {
const char *const Usage = R"HELP(duckq: search, check and edit Duck code

usage: duckq [options] <query> [or <query>]... [in <scope>...] [not in <scope>...]
       duckq [options] <file>.dk[:<line>[-<line>]]... [or <query>...]
       duckq [options] list containers|functions|enums|statics|tests|modules|files
       duckq [options] check [in <scope>...]
       duckq [options] uses <name> [as <way>...] [in <scope>...]
       duckq [options] callers|calls|what|members <name> [in <scope>...]
       duckq serve [-p <path>] [--stop]

Editing (add --dry-run before the target to preview):
  duckq write New.dk [text]              create a file (--force to overwrite)
  duckq write Player.dk:8-10 [text]      replace complete lines, inclusive
  duckq before|after <target> [text]     insert lines around a target
  duckq before|after --match <snippet> <file> [text]  at one matching line
  duckq append Player.dk [text]          add lines at the end
  duckq replace [--all] <target> <old> [new]  replace one literal match or all

Targets are a file, file:line, file:first-last or a unique function like
"Player.Update()". For edits :line means just that line. Omit the last text
argument to pipe it in. Use duckq write --help for examples.

A query is Duck with holes: _ is any one name, type or expression, ... is any
number of arguments, parameters or statements, and * inside a name is a
wildcard. Its shape says what it finds:

  Player                 all code of container Player, from every file
  Player #{   Player T{  only its static (or @{ ={ { T{) blocks
  Tier #@                enum Tier
  Player.                outline: fields, methods, statics, tests
  Spawn()                declarations of Spawn, every overload, with code
  Player.Update()        one method
  int _(Item&, ...)      functions with that signature (_ Name(...) for any result)
  Spawn(Item&, int)      the same, when the parameters are types and not values
  Item* _                fields, statics and locals of that type
  Item* _ :: null        only owning ones
  Spawn(...)             calls of Spawn (arguments make it a use)
  _.Spawn(...)           method calls      _..Tick(...)   duck calls
  ?_.Tick(...)           guarded calls     _ :: Item()    owning allocations
  _ :: _                 ownership moves   return ::_     handed-off ownership
  _.Rooms += _           appends to Rooms  for _ : _.Rooms   loops over Rooms
  P{ ... }               task starts       ${ ... }       ordered blocks
  "hello"                string literals containing hello
  // TODO                comments containing TODO
  Spawn                  (no container named Spawn) its declarations and every use
  *Desync*               every place a name like that is written

Join queries with `or` to look for several things at once. Add `in` to search
only inside modules, containers, functions written with (), folders, files or
lines of one, and `not in` to leave some out. These are words of their own,
outside the quotes. With -r one search also shows the code it found:
  duckq -r "*Boss*" or "Spawn(...)" in Game not in Game/Tests

Code can also be read by line, knowing where functions start and end:

  Game/Player.dk:660-1110   those lines (660,1110 and 660- work too)
  Game/Player.dk:316        the whole function around line 316
  Game/Player.dk            an outline of the file, or with -r its code

The name alone will do: Player.dk is every file called that. `or` joins files
and searches, and `in` narrows only the searches:
  duckq -r Player.dk Item.dk or "*Boss*" in World.dk

The compiler answers these, without building. Unlike a query, they tell things
with the same name apart:

  check                     every error a build would report
  uses Player.Health        each use and its way: read, write, call, type, ...
  uses Player as parent     only some ways (`as nothing` lists them)
  callers Spawn()           the functions that call it
  calls Player.Update       what it calls
  what Player.Update        type, comment, overrides, number of uses
  members Player            fields, properties and methods, also inherited
  uses Game/Player.dk:88:14 the name at that place, also a local

What is certain comes first. Code with errors, code that #if leaves out and calls
that may run an override follow under "maybe", with the reason.

Code under every #if is searched; "(#if CHEATS, off)" marks what this project
does not compile, and "(#if CHEATS)" what it may or may not.

Results can be piped on, and `in -` searches only inside what is piped in:
duckq results, or lines starting with path.dk or path.dk:line, as rg writes.
A query of just - is read from the pipe, so it needs no quoting.
  duckq "Update()" | duckq "Spawn(...)" in -      calls made in any Update
  git diff --name-only | duckq "_ :: _" in -      moves in the changed files

options:
  -p <path>     a .dkp project, a folder or a .dk file (default: every .dkp
                in the nearest folder that has one, else every .dk here)
  --refs        also search referenced library projects
  --json        print results as JSON
  -c, --count   print only the number of results
  -C <n>        show n lines of context around each line result
  -r, --read    show the code around each result, as much as fits in one
                answer: whole functions, or the parts around the matches
  --full        leave nothing out of -r, and don't cut long lines
  -F, --fixed   find literal text anywhere on a line, even in broken code
  -i            ignore case in names, text and comments
  --exact       leave out what uses, callers and calls are not certain of
  --target <s>  check for native, windows, linux or wasm64 (default: native, and
                wasm64 for projects with [web] settings)
  --explain     show how the query was read, without searching
  --every-file  parse files that cannot match too; only useful to check duckq
  --no-cache    neither read nor write the index in .duck/index

`duckq serve` keeps the project in memory and answers every other duckq about
it, until --stop or half an hour without a query.

Exit status: 0 when something was found, 1 when nothing was, 2 on an error.
Of check: 0 without errors in the code, 1 with some, 2 when it could not run.
)HELP";

struct Options {
    LoadOptions load;
    OutputOptions output;
    SearchOptions search;
    bool fixed = false;
    bool explain = false, help = false;
    bool read = false; // Show the code around each result.
    bool full = false; // Leave nothing out to keep it short.
    bool exact = false; // Only what the compiler is sure of.
    std::optional<duck::Target> target;
    std::vector<std::string> words;
};
// Throws std::runtime_error for an option without its value.
Options readOptions(const std::vector<std::string> &arguments) {
    Options options;
    for (size_t i = 1; i < arguments.size(); ++i) {
        const auto &a = arguments[i];
        auto value = [&]() -> const std::string & {
            if (++i >= arguments.size()) throw std::runtime_error(a + " needs a value");
            return arguments[i];
        };
        if (a == "-h" || a == "--help" || a == "help") options.help = true;
        else if (a == "-p" || a == "--project") options.load.project = fs::u8path(value());
        else if (a == "--refs") options.load.references = true;
        else if (a == "--no-cache") options.load.cache = false;
        else if (a == "--json") options.output.json = true;
        else if (a == "-c" || a == "--count") options.output.count = true;
        else if (a == "-C") {
            const auto &lines = value();
            try {
                options.output.context = std::max(0, std::stoi(lines));
            } catch (const std::exception &) {
                throw std::runtime_error("-C needs a number of lines, not " + lines);
            }
        } else if (a == "-r" || a == "--read") options.read = true;
        else if (a == "--full") options.full = true, options.output.cutLines = false;
        else if (a == "--target") options.target = targetOf(value());
        else if (a == "--exact") options.exact = true;
        else if (a == "-F" || a == "--fixed") options.fixed = true;
        else if (a == "-i") options.search.ignoreCase = true;
        else if (a == "--explain") options.explain = true;
        else if (a == "--every-file") options.search.everyFile = true;
        else if (a == "--") {
            options.words.insert(options.words.end(), arguments.begin() + long(i) + 1, arguments.end());
            break;
        } else options.words.push_back(a);
    }
    return options;
}

// "game/Player.dk:4:1: does not parse, ...": the error reads "path:line:column:
// error: message"; keep the position and the message, with the path as duckq
// prints it.
void warn(std::ostream &error, const SourceFile &file) {
    std::string reason(file.facts.error());
    reason = reason.substr(0, reason.find('\n'));
    auto where = file.display;
    if (const auto at = reason.find(": error: "); at != std::string::npos) {
        const auto position = reason.substr(0, at);
        const auto column = position.rfind(':');
        const auto line = column == std::string::npos || column == 0 ? std::string::npos : position.rfind(':', column - 1);
        if (line != std::string::npos) where += position.substr(line);
        reason = reason.substr(at + 9);
    }
    error << "duckq: warning: " << where << ": does not parse"
          << (file.facts.has(LexFailed) ? ", so only comments are searched in this file: "
              : file.facts.has(ParsedPartly) ? " in some #if branch, so only names, text and comments are searched in it: "
                                             : ", so only names, text and comments are searched in this file: ")
          << reason << '\n';
}

int listFiles(Index &index, const SearchOptions &options, std::ostream &out) {
    // A file is listed when the scopes have any line of it, and don't leave out all.
    auto names = [](const std::vector<Range> &ranges, size_t file, bool whole) {
        return std::any_of(ranges.begin(), ranges.end(), [&](const Range &r) { return r.file == file && (!whole || (r.line <= 1 && r.endLine == LastLine)); });
    };
    std::vector<size_t> files;
    for (size_t i = 0; i < index.files.size(); ++i)
        if (index.files[i].searched && (!options.scope || names(*options.scope, i, false)) && (!options.excluded || !names(*options.excluded, i, true)))
            files.push_back(i);
    index.need(files, Index::Level::Declarations);
    for (const auto i : files) {
        const auto &file = index.files[i];
        out << file.display;
        if (!file.module.empty()) out << "  (" << file.module << ")";
        if (file.facts.flags() & (LexFailed | ParseFailed)) out << "  [does not parse]";
        else if (file.facts.has(ParsedPartly)) out << "  [does not parse in every #if branch]";
        out << '\n';
    }
    return files.empty() ? 1 : 0;
}

std::string pipedQuery(std::string text) {
    text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
    const auto last = text.find_last_not_of(" \t\n");
    text.resize(last == std::string::npos ? 0 : last + 1);
    if (text.empty()) throw std::runtime_error("`-` reads the query from standard input, but nothing was piped in");
    return text;
}

void readOut(std::vector<Hit> &hits, const std::vector<ReadPlace> &asked, Options &options, Index &index, std::ostream &error);

// path.dk:660-1110 and the like: code by where it is. Those of this project go
// into `asked`; the others are shown right away.
std::vector<ReadPlace> showPlaces(const std::vector<Place> &places, const Options &options, const fs::path &workingFolder, Index &index,
                                  std::ostream &out, std::ostream &error) {
    std::vector<ReadPlace> asked;
    auto code = [&](const Place &place, size_t file, Index &from) {
        ReadPlace one{file, {}};
        if (place.kind != Place::Kind::File || !options.read) one.lines = show(place, file, from, options.output.context);
        if (place.kind != Place::Kind::File)
            for (auto &h : one.lines) h.asked = true;
        else if (!options.read && one.lines.empty() && !options.output.json && !options.output.count)
            error << "duckq: note: " << from.files[file].display << " declares nothing; -r shows its code\n";
        return one;
    };
    for (const auto &place : places) {
        if (const auto file = fileOf(place, index); file < index.files.size()) {
            asked.push_back(code(place, file, index));
            continue;
        }
        // Not a source of this project: another one's, or not listed in any.
        if (options.output.json) throw std::runtime_error(place.written + " is not in this project; --json shows files of one project at a time");
        for (auto selection : {selectionFor(place), Selection()}) {
            if (selection.origin.empty()) {
                LoadOptions alone;
                alone.project = place.path;
                selection = Selection::find(alone, workingFolder);
            }
            Index other(selection, false);
            other.refresh();
            other.view(false, workingFolder);
            const auto file = fileOf(place, other);
            if (file == other.files.size()) continue;
            auto shown = code(place, file, other);
            auto own = options;
            std::vector<Hit> hits;
            if (options.read && !options.output.count) readOut(hits, {shown}, own, other, error);
            else hits = std::move(shown.lines);
            print(out, hits, other, own.output);
            break;
        }
    }
    return asked;
}

// "9 functions and 3 other lines, 35 matches; 2 shown in part", so that a
// reader knows what is missing.
void describe(std::ostream &error, const ReadSummary &summary) {
    auto count = [](size_t n, const char *what) { return std::to_string(n) + " " + what + (n == 1 ? "" : "s"); };
    error << "duckq: " << count(summary.matches, summary.matches == 1 ? "match" : "matche") << " in ";
    if (summary.functions) error << count(summary.functions, "function");
    if (summary.others) error << (summary.functions ? " and " : "") << count(summary.others, "other place");
    if (summary.partly) error << "; " << summary.partly << " shown in part";
    if (summary.named) error << "; " << summary.named << " by name only";
    if (summary.dropped) error << "; " << summary.dropped << " left out";
    if (summary.named || summary.dropped) error << (summary.crowded ? ". The lines asked for take most of the answer: search again without them, or use --full"
                                                                  : ". Narrow the search with `in`, or use --full");
    error << '\n';
}

// Where everything is, a line for each file, before any of the code: a reader
// who cuts the answer short still knows what to ask for next.
// "duckq:   Game/Player.dk: 15 Player.Update; 40,52,60+3 Player.Draw"
// With `ranges`, the lines of each instead: "15-40 Player.Update".
void listPlaces(std::ostream &error, const std::vector<Hit> &places, const Index &index, bool ranges = false) {
    constexpr size_t MostCharacters = 2000, MostLines = 3;
    if (places.size() < (ranges ? 1 : 2)) return; // Its heading is the next line.
    size_t written = 0;
    for (size_t i = 0; i < places.size(); ++i) {
        const auto &place = places[i];
        std::string text;
        for (size_t k = 0; k < std::min(place.marked.size(), MostLines); ++k) text += (k ? "," : "") + std::to_string(place.marked[k].line);
        if (ranges) text = std::to_string(place.firstLine) + "-" + std::to_string(place.endLine);
        else if (place.marked.empty()) text = std::to_string(place.line);
        if (!ranges && place.marked.size() > MostLines) text += "+" + std::to_string(place.marked.size() - MostLines);
        if (!place.name.empty()) text += " " + place.name;
        const bool newFile = !i || place.file != places[i - 1].file;
        text = (newFile ? (i ? "\n" : "") + ("duckq:   " + index.files[place.file].display) + ": " : "; ") + text;
        if (written + text.size() > MostCharacters) {
            error << "\nduckq:   and " << places.size() - i << " more";
            break;
        }
        written += text.size();
        error << text;
    }
    error << '\n';
}

// Gathers what was found into what to print, for -r.
void readOut(std::vector<Hit> &hits, const std::vector<ReadPlace> &asked, Options &options, Index &index, std::ostream &error) {
    const auto summary = read(hits, asked, index, {options.output.context, options.output.json || options.full});
    options.output.context = 0;
    options.output.cutCode = !options.full;
    if (options.output.json) return;
    if (summary.matches) {
        describe(error, summary);
        listPlaces(error, summary.places, index);
    }
    for (const auto &cut : summary.cut) {
        const auto &name = index.files[cut.file].display;
        if (cut.shown) error << "duckq: " << name << " stops at line " << cut.shown << " of " << cut.lines;
        else error << "duckq: no room for " << name << ", " << cut.lines << " lines";
        error << "; read on with " << name << ':' << cut.shown + 1 << "-" << (cut.functions.empty() ? "\n" : ", which has\n");
        listPlaces(error, cut.functions, index, true);
    }
}

int answer(Options options, const Request &request, const std::string &input, const fs::path &workingFolder, Index &index, Model &model,
           std::ostream &out, std::ostream &error) {
    const auto asked = showPlaces(located(request.places, index), options, workingFolder, index, out, error);
    if (request.queries.empty() && request.list.empty() && !request.check && asked.empty()) return 0; // All were of other projects.

    size_t unknown = 0;
    const auto inside = resolveScopes(request.scopes, input, workingFolder, index, unknown);
    const auto outside = resolveScopes(request.excluded, input, workingFolder, index, unknown);
    if (!request.scopes.empty()) options.search.scope = &inside;
    if (!request.excluded.empty()) options.search.excluded = &outside;
    if (unknown)
        error << "duckq: note: " << unknown << " of the piped .dk files " << (unknown == 1 ? "is" : "are") << " not in this project, so not searched\n";

    if (request.check) return check(model, index, options.target, options.search, options.output, out, error);
    if (request.relation != Relation::None) {
        const bool read = options.read && !options.output.count && request.relation != Relation::What && request.relation != Relation::Members;
        auto found = relate(request, workingFolder, model, index, {options.target, options.exact}, options.search, options.output, read, out, error);
        if (!read) return found.status;
        std::stable_sort(found.hits.begin(), found.hits.end(), [](const Hit &a, const Hit &b) { return std::tie(a.file, a.line, a.column) < std::tie(b.file, b.line, b.column); });
        readOut(found.hits, asked, options, index, error);
        print(out, found.hits, index, options.output);
        return found.status;
    }
    if (request.list == "modules") {
        for (const auto &module : index.modules) out << module << '\n';
        return index.modules.empty() ? 1 : 0;
    }
    if (request.list == "links") {
        const auto builds = model.chosen(options.target);
        model.check(builds);
        size_t symbols = 0, links = 0, bytes = 0;
        for (const auto i : builds) {
            const auto &one = model.of(i).links;
            const auto all = one.allSymbols();
            const auto uses = one.allLinks();
            symbols += all.size(), links += uses.size();
            bytes += one.bytes().size();
            if (options.output.count) continue;
            for (const auto &s : all)
                if (s.file != NoFile) out << model.describe(i) << '\t' << one.path(s.file) << '\t' << s.line << '\t' << s.column << "\tsymbol\t" << word(s.kind) << '\t' << one.text(s.name) << '\t' << one.text(s.key) << '\t' << one.text(s.detail) << '\n';
            for (const auto &l : uses)
                out << model.describe(i) << '\t' << one.path(l.file) << '\t' << l.line << '\t' << l.column << '\t' << words(l.kinds) << '\t' << word(all[l.to].kind) << '\t'
                    << one.text(all[l.to].name) << '\t' << all[l.to].line << '\t' << one.text(all[l.from].name) << '\n';
        }
        error << symbols << " symbols, " << links << " links, " << bytes << " bytes\n";
        return 0;
    }
    if (request.list == "files") return listFiles(index, options.search, out);
    if (!request.list.empty()) {
        static const std::pair<const char *, ListKind> kinds[] = {{"containers", ListKind::Containers}, {"functions", ListKind::Functions},
                                                                  {"enums", ListKind::Enums}, {"statics", ListKind::Statics},
                                                                  {"tests", ListKind::Tests}};
        for (const auto &[name, kind] : kinds) {
            if (request.list != name) continue;
            auto hits = list(kind, index);
            keepScope(hits, options.search);
            print(out, hits, index, options.output);
            return hits.empty() ? 1 : 0;
        }
    }

    std::vector<Query> queries;
    for (const auto &wanted : request.queries) {
        const auto written = wanted == "-" ? pipedQuery(input) : wanted;
        try {
            if (options.fixed) {
                if (written.empty() || written.find_first_of("\r\n") != std::string::npos)
                    throw std::runtime_error("-F needs nonempty text on one line");
                auto &literal = queries.emplace_back();
                literal.kind = QueryKind::Literal;
                literal.written = written;
            } else queries.push_back(Query::parse(written, index));
        } catch (const std::exception &problem) {
            const auto hint = writtenLikeGrep(written);
            if (hint.empty()) throw;
            throw std::runtime_error(std::string(problem.what()) + "\nduckq: note: " + hint);
        }
    }
    if (options.explain) {
        for (const auto &query : queries) out << (options.fixed ? "literal " + query.written + "\n" : explain(query));
        return 0;
    }
    Found found;
    std::string counts;
    std::vector<char> empty; // By query: it found nothing.
    for (const auto &query : queries) {
        auto own = search(query, index, options.search);
        // Without this an empty answer reads as "nobody calls it".
        if (own.withoutReceiver)
            error << "duckq: note: " << own.withoutReceiver << (own.hits.empty() ? "" : " more")
                  << (own.withoutReceiver == 1 ? " place matches" : " places match")
                  << " without a receiver (a method called inside its own container, or a free function); leave out `_.` to see "
                  << (own.withoutReceiver == 1 ? "it" : "them") << " too\n";
        empty.push_back(own.hits.empty() && !own.withoutReceiver); // That has a note already.
        counts += (counts.empty() ? "" : ", ") + query.written + " " + std::to_string(own.hits.size());
        if (queries.size() == 1) found = std::move(own);
        else merge(found, std::move(own));
    }
    index.phase(("search " + std::to_string(found.candidates) + " files that could match").c_str());
    for (const auto i : found.unparsed) warn(error, index.files[i]);
    // A name that found nothing is easy to miss among the results of others.
    if (queries.size() > 1) error << "duckq: found " << counts << '\n';
    const bool nothing = !queries.empty() && found.hits.empty();
    if (options.read && !options.output.count) readOut(found.hits, asked, options, index, error);
    else {
        std::vector<Hit> all;
        for (const auto &place : asked) all.insert(all.end(), place.lines.begin(), place.lines.end());
        found.hits.insert(found.hits.begin(), std::make_move_iterator(all.begin()), std::make_move_iterator(all.end()));
    }
    print(out, found.hits, index, options.output);
    if (nothing && !options.output.json && !options.output.count) {
        error << "duckq: nothing matches";
        for (size_t i = 0; i < queries.size(); ++i) error << (i ? " or " : " ") << queries[i].written;
        const bool emptyPipe = std::count(request.scopes.begin(), request.scopes.end(), "-") && inside.empty();
        error << (emptyPipe ? ": nothing was piped in to search" : "") << '\n';
    }
    // For every query without a result, even with -c: a bare 0 is what misleads.
    const bool searched = request.scopes.empty() || !inside.empty();
    if (!options.fixed && !options.output.json && searched)
        for (size_t i = 0; i < queries.size(); ++i) {
            if (!empty[i]) continue;
            const auto about = queries.size() > 1 ? queries[i].written + ": " : std::string();
            for (const auto &note : nearMisses(queries[i], index, options.search)) error << "duckq: note: " << about << note << '\n';
            if (const auto hint = writtenLikeGrep(queries[i].written); !hint.empty()) error << "duckq: note: " << about << hint << '\n';
        }
    return nothing && request.places.empty() ? 1 : 0;
}
} // namespace

bool timingsWanted() {
#ifdef _MSC_VER
    char *setting = nullptr;
    size_t size = 0;
    _dupenv_s(&setting, &size, "DUCKQ_TIMINGS");
    const bool wanted = setting != nullptr;
    std::free(setting);
    return wanted;
#else
    return std::getenv("DUCKQ_TIMINGS") != nullptr;
#endif
}

namespace {
// An answer from the compiler's results reads them from their files as it
// goes, so a damaged one shows only when some of it was made. Then it is made
// again, from files checked whole; those that fail are for checking anew.
int relationAnswer(Options options, const Request &request, const std::string &input, const fs::path &workingFolder, Index &index, Model &model,
                   std::ostream &out, std::ostream &error) {
    for (bool again = false;; again = true) {
        std::ostringstream text, notes;
        std::exception_ptr failure;
        int status = 2;
        try {
            status = answer(options, request, input, workingFolder, index, model, text, notes);
        } catch (const DamagedIndex &) {
            if (again) throw;
            model.readWhole();
            continue;
        } catch (...) {
            failure = std::current_exception();
        }
        if (!again && model.damaged()) {
            model.readWhole();
            continue;
        }
        out << text.str(), error << notes.str();
        if (failure) std::rethrow_exception(failure);
        return status;
    }
}
} // namespace

bool servable(const std::vector<std::string> &arguments, const fs::path &workingFolder, Selection &selection) {
    try {
        const auto options = readOptions(arguments);
        if (options.help || options.words.empty() || !options.load.cache) return false;
        selection = Request::parse(options.words, workingFolder, options.fixed).selection(options.load, workingFolder);
        return true;
    } catch (const std::exception &) {
        return false;
    }
}

bool readsInput(const std::vector<std::string> &arguments, const fs::path &workingFolder) {
    try {
        const auto options = readOptions(arguments);
        return !options.help && !options.words.empty() && Request::parse(options.words, workingFolder, options.fixed).readsInput();
    } catch (const std::exception &) {
        return false;
    }
}

Outcome runCommand(const std::vector<std::string> &arguments, const fs::path &workingFolder, const std::string &input, std::ostream &out,
                   std::ostream &error, bool timings, Resident *resident) {
    Outcome outcome;
    Resident own;
    if (!resident) resident = &own;
    try {
        auto options = readOptions(arguments);
        if (options.help) {
            out << Usage;
            return outcome;
        }
        if (options.words.empty()) {
            error << Usage;
            outcome.status = 2;
            return outcome;
        }
        const auto request = Request::parse(options.words, workingFolder, options.fixed);
        const auto selection = request.selection(options.load, workingFolder);
        if (const auto identity = selection.identity(); !resident->index || resident->identity != identity) {
            resident->model.reset();
            resident->index = std::make_unique<Index>(selection, options.load.cache);
            resident->model = std::make_unique<Model>(*resident->index);
            resident->identity = identity;
            if (resident != &own) resident->model->readWhole();
        }
        auto &index = *resident->index;
        index.timings = timings ? &error : nullptr;
        index.refresh();
        index.view(options.load.references, workingFolder);
        try {
            const bool relation = request.relation != Relation::None || request.check || request.list == "links";
            outcome.status = (relation ? relationAnswer : answer)(options, request, input, workingFolder, index, *resident->model, out, error);
            index.phase("answer");
        } catch (const std::exception &e) {
            error << "duckq: " << e.what() << '\n';
            outcome.status = 2;
        }
        // As with grep, an answer that some of the code is missing from is no success.
        if (reportUnread(index.project(), error)) outcome.status = 2;
        // What was read for this query is kept for the next one, written
        // while the answer is on its way out.
        auto store = index.unsaved();
        auto checked = resident->model->unsaved();
        if (store || checked)
            outcome.writer = std::thread([store = std::move(store), checked = std::move(checked), path = index.indexFile()] {
                if (store) writeStore(path, *store);
                if (checked) checked();
            });
    } catch (const std::exception &e) {
        error << "duckq: " << e.what() << '\n';
        outcome.status = 2;
    }
    // The process is about to end: the system takes the memory back faster
    // than freeing every tree would.
    if (resident == &own) own.model.release(), own.index.release();
    return outcome;
}
} // namespace duckq
