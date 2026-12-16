#include "Hints.h"
#include <cctype>

namespace duckq {
namespace {
bool letter(char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; }
std::string places(size_t n) { return std::to_string(n) + (n == 1 ? " place" : " places"); }

// The name a query is about: Mirror for `Mirror`, `_.Mirror`, `Mirror()` and
// `Mirror(...)`. Empty for other shapes and for names with wildcards.
std::string nameOf(const Query &query) {
    std::string name;
    if ((query.kind == QueryKind::Container && !query.block) || query.kind == QueryKind::Function) name = query.name;
    else if (query.kind == QueryKind::Code && query.expression &&
             (query.expression->kind == duck::ExprKind::Call || query.expression->kind == duck::ExprKind::Member))
        name = query.expression->token.text.str();
    else if (query.signature) name = query.signature->name;
    if (const auto dot = name.rfind('.'); dot != std::string::npos) name.erase(0, dot + 1);
    return name.size() < 3 || name.find('*') != std::string::npos ? std::string() : name;
}
} // namespace

std::vector<std::string> nearMisses(const Query &query, Index &index, const SearchOptions &options) {
    std::vector<std::string> notes;
    auto count = [&](const std::string &written, const SearchOptions &with) { return search(Query::parse(written, index), index, with).hits.size(); };
    if (options.scope || options.excluded) {
        SearchOptions everywhere = options;
        everywhere.scope = everywhere.excluded = nullptr;
        if (const auto n = search(query, index, everywhere).hits.size()) notes.push_back(places(n) + " outside the scope");
    }
    const auto name = nameOf(query);
    if (name.empty()) return notes;
    // `_.Name` is every way the name is written, whatever it stands for.
    const auto exact = count("_." + name, options);
    if (exact && query.kind != QueryKind::Container) notes.push_back("`" + name + "` by itself finds " + places(exact));
    if (!exact) {
        if (const auto n = count("*" + name + "*", options)) notes.push_back("no name is exactly " + name + "; `*" + name + "*` finds " + places(n));
        else if (!options.ignoreCase) {
            SearchOptions anyCase = options;
            anyCase.ignoreCase = true;
            if (const auto found = count("*" + name + "*", anyCase)) notes.push_back("`-i \"*" + name + "*\"` finds " + places(found) + " written in another case");
        }
    }
    const auto strings = count("\"" + name + "\"", options), comments = count("// " + name, options);
    if (strings || comments) {
        std::string note = "it is in ";
        if (strings) note += std::to_string(strings) + (strings == 1 ? " string" : " strings");
        if (comments) note += (strings ? " and " : "") + std::to_string(comments) + (comments == 1 ? " comment" : " comments");
        notes.push_back(note + (strings ? ": `\"" + name + "\"`" : ":") + (comments ? " `// " + name + "`" : ""));
    }
    return notes;
}

std::string writtenLikeGrep(const std::string &query) {
    if (query.empty() || query[0] == '"' || query.compare(0, 2, "//") == 0) return {};
    // `Foo\|Bar` or `Foo|Bar`, with nothing but names between the bars.
    if (query.find('|') != std::string::npos && query.find("||") == std::string::npos) {
        std::string joined, name;
        bool names = true;
        auto end = [&] {
            if (!name.empty() && name.back() == '\\') name.pop_back();
            names = names && !name.empty();
            joined += (joined.empty() ? "\"" : " or \"") + name + "\"";
            name.clear();
        };
        for (const char c : query) {
            if (c == '|') end();
            else {
                names = names && (letter(c) || c == '*' || c == '.' || c == '\\');
                name += c;
            }
        }
        end();
        if (names) return "for several names write: duckq " + joined + ". Add * around one to find names that contain it";
    }
    for (const char *const word : {" or ", " in ", " not in "})
        if (query.find(word) != std::string::npos)
            return std::string("`") + std::string(word).substr(1, std::string(word).size() - 2) + "` goes outside the quotes: duckq \"Spawn(...)\" or \"*Boss*\" in Game";
    if (const auto at = query.find(".dk:"); at != std::string::npos && query.find(' ') == std::string::npos)
        return "lines of a file are written " + query.substr(0, at + 3) + ":120-180, or " + query.substr(0, at + 3) + ":120 for the function around one";
    if (query.find(".*") != std::string::npos || query.find("\\(") != std::string::npos || query.find("\\b") != std::string::npos || query.find("\\.") != std::string::npos)
        return "a query is Duck code, not a regular expression: Spawn(...) finds calls, *Spawn* names that contain it";
    return {};
}
} // namespace duckq
