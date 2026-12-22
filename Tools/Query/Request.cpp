#include "Request.h"
#include <algorithm>
#include <iterator>
#include <stdexcept>

namespace duckq {
namespace {
const char *const RelationWords[] = {"", "uses", "callers", "calls", "what", "members"};

// "write, read" or "write read" after `as`.
LinkKinds kindsOf(const std::vector<std::string> &words) {
    LinkKinds kinds = 0;
    for (const auto &word : words)
        for (size_t start = 0; start <= word.size();) {
            const auto comma = std::min(word.find(',', start), word.size());
            const auto one = word.substr(start, comma - start);
            start = comma + 1;
            if (one.empty()) continue;
            LinkKinds found = 0;
            for (unsigned i = 0; i < unsigned(LinkKind::Count); ++i)
                if (one == duckq::word(LinkKind(i))) found = bit(LinkKind(i));
            if (!found) throw std::runtime_error("a name is not used as `" + one + "`; the ways are " + duckq::words(bit(LinkKind::Count) - 1));
            kinds |= found;
        }
    if (!kinds) throw std::runtime_error("`as` needs a way of use after it: " + duckq::words(bit(LinkKind::Count) - 1));
    return kinds;
}
} // namespace

const char *relationWord(Relation relation) { return RelationWords[size_t(relation)]; }

Request Request::parse(const std::vector<std::string> &words, const fs::path &workingFolder, bool fixed) {
    Request request;
    if (!fixed) request.places = Place::parseAll(words, workingFolder);
    if (!request.places.empty()) return request;
    if (!fixed && words.size() == 1 && words[0] == "check") {
        request.check = true;
        return request;
    }
    if (words.size() == 1) { // Even `or` or `in`, as a name to look for.
        request.queries = words;
        return request;
    }

    // The shell splits an unquoted query into words; joining them with spaces
    // gives the query back, so `duckq _ :: Item() in Player` needs no quotes.
    std::vector<std::string> query, ways;
    size_t start = 0;
    for (size_t i = 1; i < std::size(RelationWords); ++i)
        if (!fixed && words[0] == RelationWords[i]) request.relation = Relation(i), start = 1;
    const bool names = request.relation != Relation::None;
    auto endQuery = [&](const std::string &before) {
        if (query.empty()) throw std::runtime_error("`" + before + "` needs a query before it");
        if (auto places = names || fixed ? std::vector<Place>() : Place::parseAll(query, workingFolder); !places.empty()) request.places.insert(request.places.end(), places.begin(), places.end());
        else {
            request.queries.emplace_back();
            for (const auto &word : query) request.queries.back() += (request.queries.back().empty() ? "" : " ") + word;
        }
        query.clear();
    };
    std::vector<std::string> *into = nullptr; // The scopes being read, after the queries.
    std::string opened;
    auto endScopes = [&] {
        if (into && into->empty()) throw std::runtime_error("`" + opened + "` needs a module, a container, a function written with (), a folder or a file after it");
    };
    bool as = false;
    for (size_t i = start; i < words.size(); ++i) {
        const bool excludes = words[i] == "not" && i + 1 < words.size() && words[i + 1] == "in";
        if (excludes || words[i] == "in") {
            opened = excludes ? "not in" : "in";
            as = false;
            if (into) endScopes();
            else endQuery(opened);
            into = excludes ? &request.excluded : &request.scopes;
            i += excludes;
        } else if (words[i] == "or") {
            if (into) throw std::runtime_error("`or` joins queries, so it goes before `in`; several scopes follow one `in`: in Game Core");
            endQuery("or");
            if (i + 1 == words.size()) throw std::runtime_error("`or` needs a query after it");
        } else if (names && words[i] == "as" && !into) {
            if (request.relation != Relation::Uses) throw std::runtime_error("`as` goes with `uses`: duckq uses Player.Health as write");
            as = true;
        } else if (as) ways.push_back(words[i]);
        else if (into) into->push_back(words[i]);
        else query.push_back(words[i]);
    }
    if (into) endScopes();
    else endQuery("or");
    if (std::find(words.begin(), words.end(), "as") != words.end() && request.relation == Relation::Uses) request.kinds = kindsOf(ways);
    if (request.queries.empty() && into) throw std::runtime_error("`" + opened + "` narrows a search, and there are only files before it");

    if (!fixed && !names && request.queries.size() == 1 && request.queries[0].rfind("list ", 0) == 0) {
        static const char *const kinds[] = {"containers", "functions", "enums", "statics", "tests", "modules", "files", "links"};
        const auto kind = request.queries[0].substr(5);
        if (std::find(std::begin(kinds), std::end(kinds), kind) != std::end(kinds)) request.list = kind, request.queries.clear();
    }
    if (!fixed && !names && request.queries.size() == 1 && request.queries[0] == "check") request.check = true, request.queries.clear();
    if (names && std::count(request.queries.begin(), request.queries.end(), "-")) throw std::runtime_error(std::string("`") + words[0] + "` takes names, not a query from a pipe; `in -` narrows it to what is piped in");
    size_t piped = 0;
    for (const auto *list : {&request.queries, &request.scopes, &request.excluded}) piped += size_t(std::count(list->begin(), list->end(), "-"));
    if (piped > 1) throw std::runtime_error("only one query or scope can be piped in");
    return request;
}

bool Request::readsInput() const {
    for (const auto *words : {&queries, &scopes, &excluded})
        if (std::find(words->begin(), words->end(), "-") != words->end()) return true;
    return false;
}

Selection Request::selection(const LoadOptions &load, const fs::path &workingFolder) const {
    std::error_code missing;
    const bool here = load.project.empty() && !places.empty() && fs::is_regular_file(places.front().path, missing);
    if (here && queries.empty()) return selectionFor(places.front());
    auto selection = Selection::find(load, workingFolder);
    if (here && selection.projects.empty()) return selectionFor(places.front());
    // Outside every project, a path to search in says which one is meant.
    if (load.project.empty() && selection.projects.empty())
        for (const auto &scope : scopes) {
            std::error_code error;
            const auto place = Place::parse(scope, workingFolder);
            const auto path = place ? place->path : writtenPath(scope, workingFolder);
            if (scope == "-" || !fs::exists(path, error)) continue;
            if (auto named = Selection::find(load, place ? path.parent_path() : path); !named.projects.empty()) return named;
        }
    selection.needProject(load, workingFolder);
    return selection;
}

std::vector<Range> resolveScopes(const std::vector<std::string> &scopes, const std::string &input, const fs::path &workingFolder,
                                 Index &index, size_t &unknown) {
    std::vector<Range> ranges;
    for (const auto &scope : scopes) {
        if (scope == "-") {
            const auto piped = pipedRanges(input, workingFolder, index, unknown);
            ranges.insert(ranges.end(), piped.begin(), piped.end());
        } else if (const auto place = Place::parse(scope, workingFolder); place && place->kind != Place::Kind::File) {
            const auto known = located({*place}, index).front();
            const auto file = fileOf(known, index);
            if (file == index.files.size()) throw std::runtime_error(scope + " is not in this project");
            ranges.push_back(rangeOf(known, file, index));
        } else {
            const auto named = scopeRanges(scope, workingFolder, index);
            ranges.insert(ranges.end(), named.begin(), named.end());
        }
    }
    return ranges;
}
} // namespace duckq
