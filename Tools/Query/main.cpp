// duckq: search a Duck project by writing the code you are looking for.
#include "Output.h"
#include <algorithm>
#include <iostream>
#include <sstream>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#endif

namespace {
const char *const Usage = R"(duckq: search Duck code by writing the code you are looking for

usage: duckq [options] <query> [in <scope>]
       duckq [options] list containers|functions|enums|statics|tests|modules|files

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

Add `in <scope>` to search only inside a module, a container, a function
written with (), or a folder or file: duckq _ :: _ in Player.Update()

options:
  -p <path>     a .dkp project, a folder or a .dk file (default: every .dkp
                in the nearest folder that has one, else every .dk here)
  --refs        also search referenced library projects
  --json        print results as JSON
  -c, --count   print only the number of results
  -C <n>        show n lines of context around each line result
  -i            ignore case in names, text and comments
  --explain     show how the query was read, without searching

Exit status: 0 when something was found, 1 when nothing was, 2 on an error.
)";

int fail(const std::string &message) {
    std::cerr << "duckq: " << message << '\n';
    return 2;
}

int run(const std::vector<std::string> &arguments) {
    duckq::LoadOptions load;
    duckq::OutputOptions output;
    duckq::SearchOptions searchOptions;
    bool explainOnly = false;
    std::vector<std::string> words;
    for (size_t i = 1; i < arguments.size(); ++i) {
        const auto &a = arguments[i];
        auto value = [&]() -> const std::string & {
            if (++i >= arguments.size()) throw std::runtime_error(a + " needs a value");
            return arguments[i];
        };
        if (a == "-h" || a == "--help" || a == "help") {
            std::cout << Usage;
            return 0;
        }
        if (a == "-p" || a == "--project") load.project = std::filesystem::u8path(value());
        else if (a == "--refs") load.references = true;
        else if (a == "--json") output.json = true;
        else if (a == "-c" || a == "--count") output.count = true;
        else if (a == "-C") output.context = std::max(0, std::stoi(value()));
        else if (a == "-i") searchOptions.ignoreCase = true;
        else if (a == "--explain") explainOnly = true;
        else if (a == "--") {
            words.insert(words.end(), arguments.begin() + long(i) + 1, arguments.end());
            break;
        } else words.push_back(a);
    }
    if (words.empty()) {
        std::cerr << Usage;
        return 2;
    }

    // `list <kind>`, unless `list` is a name being searched for.
    static const std::vector<std::string> listKinds{"containers", "functions", "enums", "statics", "tests", "modules", "files"};
    const bool listing = words.size() == 2 && words[0] == "list" &&
                         std::find(listKinds.begin(), listKinds.end(), words[1]) != listKinds.end();

    // The shell splits an unquoted query into words; joining them with spaces
    // gives the query back, so `duckq _ :: Item() in Player` needs no quotes.
    std::string scope;
    if (!listing && words.size() >= 3 && words[words.size() - 2] == "in") {
        scope = words.back();
        words.resize(words.size() - 2);
    }
    std::string written;
    for (const auto &w : words) written += (written.empty() ? "" : " ") + w;

    const auto index = duckq::Index::load(load);

    if (listing) {
        const auto &kind = words[1];
        if (kind == "modules") {
            for (const auto &module : index.modules) std::cout << module << '\n';
            return index.modules.empty() ? 1 : 0;
        }
        if (kind == "files") {
            size_t shown = 0;
            for (const auto &file : index.files)
                if (file.searched) {
                    std::cout << file.display;
                    if (!file.module.empty()) std::cout << "  (" << file.module << ")";
                    if (!file.error.empty()) std::cout << "  [does not parse]";
                    std::cout << '\n';
                    ++shown;
                }
            return shown ? 0 : 1;
        }
        const auto listKind = kind == "containers" ? duckq::ListKind::Containers
                            : kind == "functions"  ? duckq::ListKind::Functions
                            : kind == "enums"      ? duckq::ListKind::Enums
                            : kind == "statics"    ? duckq::ListKind::Statics
                                                   : duckq::ListKind::Tests;
        const auto hits = duckq::list(listKind, index);
        duckq::print(std::cout, hits, index, output);
        return hits.empty() ? 1 : 0;
    }

    const auto query = duckq::Query::parse(written, index);
    if (explainOnly) {
        std::cout << duckq::explain(query);
        return 0;
    }

    // Files that did not parse are still searched for text, comments and
    // names; say so when the query needs the parsed code.
    const bool textual = query.kind == duckq::QueryKind::Text || query.kind == duckq::QueryKind::Comment;
    if (!textual)
        for (const auto &file : index.files)
            if (file.searched && !file.error.empty()) {
                // The error reads "path:line:column: error: message"; keep the
                // position and the message, with the path as duckq prints it.
                auto reason = file.error.substr(0, file.error.find('\n'));
                std::string where = file.display;
                if (const auto at = reason.find(": error: "); at != std::string::npos) {
                    const auto position = reason.substr(0, at);
                    const auto column = position.rfind(':');
                    const auto line = column == std::string::npos || column == 0 ? std::string::npos : position.rfind(':', column - 1);
                    if (line != std::string::npos) where += position.substr(line);
                    reason = reason.substr(at + 9);
                }
                std::cerr << "duckq: warning: " << where << ": does not parse, so only names, text and comments are "
                          << "searched in this file: " << reason << '\n';
            }

    std::vector<duckq::Range> ranges;
    if (!scope.empty()) {
        ranges = duckq::scopeRanges(scope, index);
        searchOptions.scope = &ranges;
    }
    const auto hits = duckq::search(query, index, searchOptions);
    duckq::print(std::cout, hits, index, output);
    if (hits.empty() && !output.json && !output.count) std::cerr << "duckq: nothing matches " << written << '\n';
    return hits.empty() ? 1 : 0;
}

int guarded(const std::vector<std::string> &arguments) {
    try {
        return run(arguments);
    } catch (const std::exception &error) {
        return fail(error.what());
    }
}
} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t **argv) {
    SetConsoleOutputCP(CP_UTF8);
    std::vector<std::string> arguments;
    for (int i = 0; i < argc; ++i) {
        const int size = WideCharToMultiByte(CP_UTF8, 0, argv[i], -1, nullptr, 0, nullptr, nullptr);
        std::string text(size_t(size > 0 ? size - 1 : 0), '\0');
        if (size > 1) WideCharToMultiByte(CP_UTF8, 0, argv[i], -1, text.data(), size, nullptr, nullptr);
        arguments.push_back(std::move(text));
    }
    return guarded(arguments);
}
#else
int main(int argc, char **argv) { return guarded(std::vector<std::string>(argv, argv + argc)); }
#endif
