#include "Request.h"
#include <algorithm>
#include <stdexcept>

namespace duckq {
Request Request::parse(const std::vector<std::string> &words, const fs::path &workingFolder) {
    Request request;
    request.places = Place::parseAll(words, workingFolder);
    if (!request.places.empty()) return request;
    if (words.size() == 1) { // Even `or` or `in`, as a name to look for.
        request.queries = words;
        return request;
    }

    // The shell splits an unquoted query into words; joining them with spaces
    // gives the query back, so `duckq _ :: Item() in Player` needs no quotes.
    std::vector<std::string> query;
    auto endQuery = [&](const std::string &before) {
        if (query.empty()) throw std::runtime_error("`" + before + "` needs a query before it");
        if (auto places = Place::parseAll(query, workingFolder); !places.empty()) request.places.insert(request.places.end(), places.begin(), places.end());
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
    for (size_t i = 0; i < words.size(); ++i) {
        const bool excludes = words[i] == "not" && i + 1 < words.size() && words[i + 1] == "in";
        if (excludes || words[i] == "in") {
            opened = excludes ? "not in" : "in";
            if (into) endScopes();
            else endQuery(opened);
            into = excludes ? &request.excluded : &request.scopes;
            i += excludes;
        } else if (words[i] == "or") {
            if (into) throw std::runtime_error("`or` joins queries, so it goes before `in`; several scopes follow one `in`: in Game Core");
            endQuery("or");
            if (i + 1 == words.size()) throw std::runtime_error("`or` needs a query after it");
        } else if (into) into->push_back(words[i]);
        else query.push_back(words[i]);
    }
    if (into) endScopes();
    else endQuery("or");
    if (request.queries.empty() && into) throw std::runtime_error("`" + opened + "` narrows a search, and there are only files before it");

    if (request.queries.size() == 1 && request.queries[0].rfind("list ", 0) == 0) {
        static const char *const kinds[] = {"containers", "functions", "enums", "statics", "tests", "modules", "files"};
        const auto kind = request.queries[0].substr(5);
        if (std::find(std::begin(kinds), std::end(kinds), kind) != std::end(kinds)) request.list = kind, request.queries.clear();
    }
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
