#include "Command.h"
#include "Output.h"
#include "Places.h"
#include <algorithm>
#include <cstdlib>
#include <ostream>

namespace duckq {
namespace {
const char *const Usage = R"HELP(duckq: search Duck code by writing the code you are looking for

usage: duckq [options] <query> [in <scope>]
       duckq [options] list containers|functions|enums|statics|tests|modules|files
       duckq serve [-p <path>] [--stop]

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

Add `in <scope>` to search only inside a module, a container, a function
written with (), a folder, a file or lines of one: duckq _ :: _ in Player.Update()

Code can also be read by line, knowing where functions start and end:

  Game/Player.dk:660-1110   those lines (660,1110 and 660- work too)
  Game/Player.dk:316        the whole function around line 316
  Game/Player.dk            an outline of the file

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
  -r, --read    show the code around each result: its whole function when
                short, the parts around the matches when long
  -i            ignore case in names, text and comments
  --explain     show how the query was read, without searching
  --every-file  parse files that cannot match too; only useful to check duckq
  --no-cache    neither read nor write the index in .duck/index

`duckq serve` keeps the project in memory and answers every other duckq about
it, until --stop or half an hour without a query.

Exit status: 0 when something was found, 1 when nothing was, 2 on an error.
)HELP";

struct Options {
    LoadOptions load;
    OutputOptions output;
    SearchOptions search;
    bool explain = false, help = false;
    bool read = false; // Show the code around each result.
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
    error << "duckq: warning: " << where << ": does not parse, so only names, text and comments are searched in this file: "
          << reason << '\n';
}

int listFiles(Index &index, std::ostream &out) {
    std::vector<size_t> files;
    for (size_t i = 0; i < index.files.size(); ++i)
        if (index.files[i].searched) files.push_back(i);
    index.need(files, Index::Level::Declarations);
    for (const auto i : files) {
        const auto &file = index.files[i];
        out << file.display;
        if (!file.module.empty()) out << "  (" << file.module << ")";
        if (file.facts.flags() & (LexFailed | ParseFailed)) out << "  [does not parse]";
        out << '\n';
    }
    return files.empty() ? 1 : 0;
}

bool queryFromInput(const std::vector<std::string> &words) {
    return !words.empty() && words[0] == "-" && (words.size() == 1 || (words.size() == 3 && words[1] == "in"));
}
bool scopeFromInput(const std::vector<std::string> &words) {
    return words.size() >= 3 && words[words.size() - 2] == "in" && words.back() == "-";
}

// The project a command is about: the one given with -p, or that of the first
// file it names by place, or that of the working folder.
Selection selectionOf(const Options &options, const fs::path &workingFolder) {
    if (options.load.project.empty())
        if (const auto places = Place::parseAll(options.words, workingFolder); !places.empty()) return selectionFor(places.front());
    return Selection::find(options.load, workingFolder);
}

// path.dk:660-1110 and the like: code by where it is.
int showPlaces(const std::vector<Place> &places, const Options &options, const fs::path &workingFolder, Index &index, std::ostream &out) {
    for (const auto &place : places) {
        auto print = [&](Index &from, size_t file) { duckq::print(out, show(place, file, from, options.output.context), from, options.output); };
        if (const auto file = fileOf(place, index); file < index.files.size()) {
            print(index, file);
            continue;
        }
        // Not a source of this project: another one's, or not listed in any.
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
            print(other, file);
            break;
        }
    }
    return 0;
}

int answer(Options &options, const std::string &input, const fs::path &workingFolder, Index &index, std::ostream &out, std::ostream &error) {
    auto &words = options.words;
    if (const auto places = Place::parseAll(words, workingFolder); !places.empty()) {
        auto shown = options;
        // One JSON list needs one index, so several places go one at a time.
        if (shown.output.json && places.size() > 1) throw std::runtime_error("--json shows one place at a time");
        return showPlaces(places, shown, workingFolder, index, out);
    }
    // `list <kind>`, unless `list` is a name being searched for.
    static const std::pair<const char *, ListKind> kinds[] = {{"containers", ListKind::Containers}, {"functions", ListKind::Functions},
                                                              {"enums", ListKind::Enums}, {"statics", ListKind::Statics},
                                                              {"tests", ListKind::Tests}};
    if (words.size() == 2 && words[0] == "list") {
        if (words[1] == "modules") {
            for (const auto &module : index.modules) out << module << '\n';
            return index.modules.empty() ? 1 : 0;
        }
        if (words[1] == "files") return listFiles(index, out);
        for (const auto &[name, kind] : kinds)
            if (words[1] == name) {
                const auto hits = list(kind, index);
                print(out, hits, index, options.output);
                return hits.empty() ? 1 : 0;
            }
    }

    // The shell splits an unquoted query into words; joining them with spaces
    // gives the query back, so `duckq _ :: Item() in Player` needs no quotes.
    std::string scope;
    const bool pipedQuery = queryFromInput(words), pipedScope = scopeFromInput(words);
    if (pipedQuery && pipedScope) throw std::runtime_error("only one of the query and the scope can be piped in");
    if (words.size() >= 3 && words[words.size() - 2] == "in") {
        scope = words.back();
        words.resize(words.size() - 2);
    }
    std::string written;
    for (const auto &w : words) written += (written.empty() ? "" : " ") + w;
    if (pipedQuery) {
        written = input;
        written.erase(std::remove(written.begin(), written.end(), '\r'), written.end());
        const auto last = written.find_last_not_of(" \t\n");
        written.resize(last == std::string::npos ? 0 : last + 1);
        if (written.empty()) throw std::runtime_error("`-` reads the query from standard input, but nothing was piped in");
    }

    const auto query = Query::parse(written, index);
    if (options.explain) {
        out << explain(query);
        return 0;
    }
    std::vector<Range> ranges;
    if (pipedScope) {
        size_t unknown = 0;
        ranges = pipedRanges(input, workingFolder, index, unknown);
        options.search.scope = &ranges;
        if (unknown)
            error << "duckq: note: " << unknown << " of the piped .dk files " << (unknown == 1 ? "is" : "are") << " not in this project, so not searched\n";
    } else if (const auto place = Place::parse(scope, workingFolder); place && place->kind != Place::Kind::File) {
        const auto file = fileOf(*place, index);
        if (file == index.files.size()) throw std::runtime_error(scope + " is not in this project");
        ranges.push_back(rangeOf(*place, file, index));
        options.search.scope = &ranges;
    } else if (!scope.empty()) {
        ranges = scopeRanges(scope, index);
        options.search.scope = &ranges;
    }
    auto found = search(query, index, options.search);
    index.phase(("search " + std::to_string(found.candidates) + " files that could match").c_str());
    for (const auto i : found.unparsed) warn(error, index.files[i]);
    if (options.read && !options.output.count)
        if (const auto brief = read(found.hits, index, options.output.context); brief && !options.output.json)
            error << "duckq: note: too much to show: " << brief << (brief == 1 ? " function shows" : " functions show")
                  << " only matching lines; narrow the search with `in` to read more\n";
    print(out, found.hits, index, options.output);
    if (found.hits.empty() && !options.output.json && !options.output.count) error << "duckq: nothing matches " << written << (pipedScope && ranges.empty() ? ": nothing was piped in to search" : "") << '\n';
    // Without this an empty answer reads as "nobody calls it".
    if (found.withoutReceiver)
        error << "duckq: note: " << found.withoutReceiver << (found.hits.empty() ? "" : " more")
              << (found.withoutReceiver == 1 ? " place matches" : " places match")
              << " without a receiver (a method called inside its own container, or a free function); leave out `_.` to see "
              << (found.withoutReceiver == 1 ? "it" : "them") << " too\n";
    return found.hits.empty() ? 1 : 0;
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

bool servable(const std::vector<std::string> &arguments, const fs::path &workingFolder, Selection &selection) {
    try {
        const auto options = readOptions(arguments);
        if (options.help || options.words.empty() || !options.load.cache) return false;
        selection = selectionOf(options, workingFolder);
        return true;
    } catch (const std::exception &) {
        return false;
    }
}

bool readsInput(const std::vector<std::string> &arguments) {
    try {
        const auto options = readOptions(arguments);
        return !options.help && (queryFromInput(options.words) || scopeFromInput(options.words));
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
        const auto selection = selectionOf(options, workingFolder);
        if (const auto identity = selection.identity(); !resident->index || resident->identity != identity) {
            resident->index = std::make_unique<Index>(selection, options.load.cache);
            resident->identity = identity;
        }
        auto &index = *resident->index;
        index.timings = timings ? &error : nullptr;
        index.refresh();
        index.view(options.load.references, workingFolder);
        try {
            outcome.status = answer(options, input, workingFolder, index, out, error);
            index.phase("answer");
        } catch (const std::exception &e) {
            error << "duckq: " << e.what() << '\n';
            outcome.status = 2;
        }
        // What was read for this query is kept for the next one, written
        // while the answer is on its way out.
        if (auto store = index.unsaved())
            outcome.writer = std::thread([store = std::move(store), path = index.indexFile()] { writeStore(path, *store); });
    } catch (const std::exception &e) {
        error << "duckq: " << e.what() << '\n';
        outcome.status = 2;
    }
    // The process is about to end: the system takes the memory back faster
    // than freeing every tree would.
    if (resident == &own) own.index.release();
    return outcome;
}
} // namespace duckq
