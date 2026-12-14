#include "Index.h"
#include "Workers.h"
#include "../../BuildTool/Project.h"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>

namespace duckq {
using duck::Tok;
using duck::Token;

const char *blockOpener(BlockKind kind) {
    switch (kind) {
    case BlockKind::Instance: return "{";
    case BlockKind::Static: return "#{";
    case BlockKind::Getter: return "@{";
    case BlockKind::Setter: return "={";
    case BlockKind::Test: return "T{";
    case BlockKind::Enum: return "#@{";
    }
    return "";
}

bool word(const Token &t) {
    if (t.string || t.text.empty()) return false;
    const char c = t.text[0];
    return std::isalpha(static_cast<unsigned char>(c)) || c == '_';
}

bool wildcard(const std::string &pattern, const std::string &text) {
    // Iterative glob with backtracking to the last star.
    size_t p = 0, t = 0, star = std::string::npos, mark = 0;
    while (t < text.size()) {
        if (p < pattern.size() && pattern[p] == '*') {
            star = p++;
            mark = t;
        } else if (p < pattern.size() && pattern[p] == text[t]) {
            ++p;
            ++t;
        } else if (star != std::string::npos) {
            p = star + 1;
            t = ++mark;
        } else return false;
    }
    while (p < pattern.size() && pattern[p] == '*') ++p;
    return p == pattern.size();
}

bool nameMatches(const std::string &written, const std::string &qualified) {
    if (wildcard(written, qualified)) return true;
    // Compare against each dotted suffix: Inner, then Game.Inner.
    for (size_t dot = qualified.find('.'); dot != std::string::npos; dot = qualified.find('.', dot + 1))
        if (wildcard(written, qualified.substr(dot + 1))) return true;
    return false;
}

std::string SourceFile::lineText(int line) const {
    if (line < 1 || line > lineCount()) return {};
    const size_t start = lineStarts[size_t(line - 1)];
    size_t end = line < lineCount() ? lineStarts[size_t(line)] : text.size();
    while (end > start && (text[end - 1] == '\n' || text[end - 1] == '\r')) --end;
    return text.substr(start, end - start);
}

namespace {
std::string readFile(const fs::path &path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot read " + path.u8string());
    std::ostringstream out;
    out << in.rdbuf();
    auto text = out.str();
    if (text.compare(0, 3, "\xEF\xBB\xBF") == 0) text.erase(0, 3);
    return text;
}

std::string displayPath(const fs::path &path) {
    std::error_code error;
    const auto relative = fs::relative(path, fs::current_path(), error);
    if (!error && !relative.empty() && *relative.begin() != "..") return relative.generic_u8string();
    return path.generic_u8string();
}

// Comments, found in the raw text because the lexer drops them. Strings and
// character literals are skipped so a "//" inside one is not a comment.
void findComments(SourceFile &file) {
    const auto &s = file.text;
    int line = 1;
    size_t lineStart = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '\n') {
            ++line;
            lineStart = i + 1;
        } else if (c == '"' || c == '\'') {
            for (++i; i < s.size() && s[i] != c && s[i] != '\n'; ++i)
                if (s[i] == '\\') ++i;
            if (i < s.size() && s[i] == '\n') {
                ++line;
                lineStart = i + 1;
            }
        } else if (c == '/' && i + 1 < s.size() && s[i + 1] == '/') {
            size_t end = s.find('\n', i);
            if (end == std::string::npos) end = s.size();
            auto text = s.substr(i + 2, end - i - 2);
            if (!text.empty() && text.back() == '\r') text.pop_back();
            file.comments.push_back({line, int(i - lineStart) + 1, text});
            i = end - 1;
        } else if (c == '/' && i + 1 < s.size() && s[i + 1] == '*') {
            const int startLine = line, column = int(i - lineStart) + 1;
            size_t end = s.find("*/", i + 2);
            if (end == std::string::npos) end = s.size();
            for (size_t k = i; k < end; ++k)
                if (s[k] == '\n') {
                    ++line;
                    lineStart = k + 1;
                }
            file.comments.push_back({startLine, column, s.substr(i + 2, end - i - 2)});
            i = end + 1;
        }
    }
}

bool punct(const std::vector<Token> &tokens, size_t k, Tok kind) {
    return k < tokens.size() && !tokens[k].string && tokens[k].text == kind;
}
size_t closingBrace(const std::vector<Token> &tokens, size_t open) {
    int nesting = 0;
    for (size_t k = open; k < tokens.size(); ++k) {
        if (tokens[k].string) continue;
        if (tokens[k].text == Tok::LeftBrace) ++nesting;
        else if (tokens[k].text == Tok::RightBrace && --nesting == 0) return k;
    }
    return tokens.size() - 1;
}
// Whether [k, end) is comma-separated dotted names that lead to a body: a
// parent list or an enum's underlying type. Mirrors the parser's check.
bool namesBeforeBody(const std::vector<Token> &tokens, size_t k, size_t end) {
    auto skipLines = [&] { while (k < end && punct(tokens, k, Tok::Newline)) ++k; };
    while (true) {
        skipLines();
        if (k >= end || !word(tokens[k])) return false;
        for (++k; punct(tokens, k, Tok::Dot); ++k) {
            ++k;
            if (k >= end || !word(tokens[k])) return false;
        }
        skipLines();
        if (k < end && (punct(tokens, k, Tok::LeftBrace) || punct(tokens, k, Tok::Hash))) return true;
        if (!punct(tokens, k, Tok::Comma)) return false;
        ++k;
    }
}
bool adjacent(const Token &a, const Token &b) {
    return a.line == b.line && b.column == a.column + int(a.text.size());
}

// Finds the container and enum declarations in [begin, end), one declaration
// level, as the parser's collectScope does, recording where each block is.
// Static bodies are scanned again with the container's name as prefix.
void scanScope(const std::vector<Token> &tokens, size_t begin, size_t end, const std::string &prefix,
               size_t file, std::vector<Fragment> &out) {
    for (size_t i = begin; i < end; ++i) {
        const auto &t = tokens[i];
        if (t.string) continue;
        if (t.text == Tok::LeftBrace) {
            i = closingBrace(tokens, i);
            continue;
        }
        if (!word(t)) continue;
        if (t.text == Tok::Macro && punct(tokens, i + 2, Tok::LeftParen)) {
            size_t k = i + 2;
            while (k < end && !punct(tokens, k, Tok::LeftBrace)) ++k;
            i = k < end ? closingBrace(tokens, k) : end;
            continue;
        }
        if (t.text == Tok::If || t.text == Tok::Else || t.text == Tok::For || t.text == Tok::While || t.text == Tok::Do) {
            while (i < end && !punct(tokens, i, Tok::Newline)) {
                if (punct(tokens, i, Tok::LeftBrace)) i = closingBrace(tokens, i);
                ++i;
            }
            continue;
        }
        size_t next = i + 1;
        while (punct(tokens, next, Tok::Newline)) ++next;
        if (next >= end) continue;
        if (punct(tokens, next, Tok::Colon) && !namesBeforeBody(tokens, next + 1, end)) continue;

        const std::string name = prefix + t.text.str();
        size_t chain = next;
        if (punct(tokens, next, Tok::Colon) || (punct(tokens, next, Tok::Hash) && punct(tokens, next + 1, Tok::At))) {
            size_t stop = next;
            while (stop < end && (tokens[stop].string || (tokens[stop].text != Tok::Hash && tokens[stop].text != Tok::LeftBrace)))
                ++stop;
            const bool parents = punct(tokens, next, Tok::Colon) && stop < end &&
                                 (punct(tokens, stop, Tok::LeftBrace) ||
                                  (punct(tokens, stop, Tok::Hash) && punct(tokens, stop + 1, Tok::LeftBrace)));
            if (!parents) {
                if (punct(tokens, stop, Tok::Hash) && punct(tokens, stop + 1, Tok::At) && punct(tokens, stop + 2, Tok::LeftBrace)) {
                    const size_t close = closingBrace(tokens, stop + 2);
                    Fragment fragment{FragmentKind::Enum, name, file, t.line, tokens[close].line, t.line, {}};
                    fragment.blocks.push_back({BlockKind::Enum, tokens[stop].line, tokens[close].line});
                    out.push_back(std::move(fragment));
                    i = close;
                } else i = stop - 1;
                continue;
            }
            chain = stop;
        }

        Fragment fragment{FragmentKind::Container, name, file, t.line, t.line, t.line, {}};
        size_t last = std::string::npos;
        for (size_t k = chain;;) {
            BlockKind kind;
            size_t open;
            if (punct(tokens, k, Tok::LeftBrace)) kind = BlockKind::Instance, open = k;
            else if (last != std::string::npos && punct(tokens, k, Tok::T) && punct(tokens, k + 1, Tok::LeftBrace) &&
                     adjacent(tokens[k], tokens[k + 1]))
                kind = BlockKind::Test, open = k + 1;
            else if (punct(tokens, k, Tok::Hash) && punct(tokens, k + 1, Tok::LeftBrace)) kind = BlockKind::Static, open = k + 1;
            else if (last != std::string::npos && punct(tokens, k, Tok::At) && punct(tokens, k + 1, Tok::LeftBrace))
                kind = BlockKind::Getter, open = k + 1;
            else if (last != std::string::npos && punct(tokens, k, Tok::Assign) && punct(tokens, k + 1, Tok::LeftBrace))
                kind = BlockKind::Setter, open = k + 1;
            else break;

            const size_t close = closingBrace(tokens, open);
            fragment.blocks.push_back({kind, tokens[k].line, tokens[close].line});
            if (kind == BlockKind::Static) scanScope(tokens, open + 1, close, name + ".", file, out);
            last = close;
            k = close + 1;
            if (punct(tokens, k, Tok::Newline)) ++k;
        }
        if (last == std::string::npos) continue;
        fragment.endLine = tokens[last].line;
        out.push_back(std::move(fragment));
        i = last;
    }
}

} // namespace

int leadingComments(const SourceFile &file, int line) {
    auto isComment = [&](int l) {
        auto text = file.lineText(l);
        const auto first = text.find_first_not_of(" \t");
        return first != std::string::npos && text.compare(first, 2, "//") == 0;
    };
    while (line > 1 && isComment(line - 1)) --line;
    return line;
}

namespace {

// Adds a file to read; its text and tokens are filled in by readAndLex.
void addFile(Index &index, const fs::path &path, const std::string &module, bool searched) {
    SourceFile file;
    file.path = path;
    file.display = displayPath(path);
    file.module = module;
    file.searched = searched;
    duck::registerSource(path.u8string()); // Before the parallel phases freeze the table.
    index.files.push_back(std::move(file));
}

// Reads one file, finds its comments and lexes it. Runs on worker threads,
// so it must not throw: a failure is kept in the file's error.
void readAndLex(SourceFile &file) {
    try {
        file.text = readFile(file.path);
        file.lineStarts.push_back(0);
        for (size_t i = 0; i < file.text.size(); ++i)
            if (file.text[i] == '\n' && i + 1 < file.text.size()) file.lineStarts.push_back(i + 1);
        findComments(file);
        file.tokens = duck::preprocess(duck::lex(file.text, duck::findSource(file.path.u8string())));
    } catch (const std::exception &error) {
        file.tokens.clear();
        file.error = error.what();
    }
}

// The project files of the nearest folder, from `start` upward, that has any.
// A folder can hold several variants (Game.dkp, Game.Web.dkp, Game.Server.dkp):
// all of them are searched together, so no platform's files are missed.
std::vector<fs::path> findProjects(const fs::path &start) {
    for (auto folder = start;; folder = folder.parent_path()) {
        std::vector<fs::path> found;
        std::error_code error;
        for (const auto &item : fs::directory_iterator(folder, error))
            if (item.is_regular_file() && item.path().extension() == ".dkp") found.push_back(item.path());
        if (!found.empty()) {
            std::sort(found.begin(), found.end());
            return found;
        }
        if (folder == folder.parent_path()) return {};
    }
}

void loadFolder(Index &index, const fs::path &folder) {
    std::vector<fs::path> paths;
    for (auto it = fs::recursive_directory_iterator(folder); it != fs::recursive_directory_iterator(); ++it) {
        const auto name = it->path().filename().u8string();
        if (it->is_directory() && (name.empty() || name[0] == '.' || name == "build")) {
            it.disable_recursion_pending();
            continue;
        }
        if (it->is_regular_file() && it->path().extension() == ".dk") paths.push_back(fs::canonical(it->path()));
    }
    std::sort(paths.begin(), paths.end());
    for (const auto &path : paths) addFile(index, path, "", true);
}
} // namespace

Index Index::load(const LoadOptions &options) {
    // DUCKQ_TIMINGS=1 prints how long each loading phase took, to stderr.
#ifdef _MSC_VER
    char *setting = nullptr;
    size_t settingSize = 0;
    _dupenv_s(&setting, &settingSize, "DUCKQ_TIMINGS");
    const bool timings = setting != nullptr;
    std::free(setting);
#else
    const bool timings = std::getenv("DUCKQ_TIMINGS") != nullptr;
#endif
    auto last = std::chrono::steady_clock::now();
    auto phase = [&](const char *name) {
        const auto now = std::chrono::steady_clock::now();
        if (timings)
            std::cerr << "duckq: " << name << ": "
                      << std::chrono::duration_cast<std::chrono::milliseconds>(now - last).count() << " ms\n";
        last = now;
    };
    Index index;
    std::vector<fs::path> projects;
    if (options.project.empty()) {
        projects = findProjects(fs::current_path());
        index.origin = projects.empty() ? fs::current_path() : projects.front().parent_path();
    } else {
        if (!fs::exists(options.project)) throw std::runtime_error("not found: " + options.project.u8string());
        index.origin = fs::canonical(options.project);
        if (options.project.extension() == ".dkp") projects.push_back(options.project);
    }

    // Variants list the same folders again and again; walk each pattern once.
    duckbuild::cacheGlobs = true;
    if (projects.empty() && fs::is_directory(index.origin)) loadFolder(index, index.origin);
    else if (projects.empty()) addFile(index, index.origin, "", true);
    else {
        // Every project, for every system its {system} patterns can name, so
        // Windows-, Linux- and Web-only files are all found. A file is read
        // once, under the first module that lists it.
        std::map<fs::path, size_t> seen;
        std::set<fs::path> systemPatterns; // Projects whose sources depend on the system.
        std::string firstError;
        size_t loaded = 0;
        for (const auto &path : projects)
            for (const char *target : {"native", "linux", "wasm64"}) {
                // Another system only changes what {system} names.
                if (target != std::string("native") && !systemPatterns.count(path)) continue;
                try {
                    duckbuild::ProjectOptions projectOptions;
                    projectOptions.project = path;
                    projectOptions.target = target;
                    duckbuild::ProjectFile project(projectOptions);
                    const auto plan = project.plan("");
                    for (const auto &[id, module] : project.modules)
                        for (const auto &pattern : module.patterns)
                            if (pattern.find("{system}") != std::string::npos) systemPatterns.insert(path);
                    for (const auto &[id, paths] : plan) {
                        const bool searched = project.ownModules.count(id) != 0 || options.references;
                        if (searched && std::find(index.modules.begin(), index.modules.end(), id) == index.modules.end())
                            index.modules.push_back(id);
                        for (const auto &file : paths) {
                            const auto [at, added] = seen.emplace(file, index.files.size());
                            if (added) addFile(index, file, id, searched);
                            else if (searched && !index.files[at->second].searched) {
                                index.files[at->second].searched = true;
                                index.files[at->second].module = id;
                            }
                        }
                    }
                    ++loaded;
                } catch (const std::exception &error) {
                    if (firstError.empty()) firstError = path.filename().u8string() + ": " + error.what();
                }
            }
        if (!loaded) throw std::runtime_error(firstError);
    }

    phase("read projects");
    // Reading, lexing and parsing each file is independent work, done on
    // several threads, as duckc does. Paths are all registered by now.
    duck::freezeSources(true);
    duck::parallelFor(index.files.size(), [&](size_t i) { readAndLex(index.files[i]); });
    duck::freezeSources(false);
    phase("read and lex files");

    // The standard library (Net, Http, Json, DB, Crypto) reaches duckc as
    // built-in interfaces; its container names come from its sources here.
#ifdef DUCK_SOURCE_DIR
    std::error_code missing;
    for (const auto &library : fs::directory_iterator(fs::u8path(DUCK_SOURCE_DIR) / "Standard", missing))
        for (const auto &item : fs::directory_iterator(library.path(), missing))
            if (item.path().extension() == ".dk") {
                try {
                    const auto tokens = duck::preprocess(duck::lex(readFile(item.path()), duck::registerSource(item.path().u8string())));
                    duck::collectContainerNames(tokens, index.containerNames);
                } catch (const std::exception &) {
                }
            }
#endif
    // Container names and macros from every file, so constructors and macro
    // calls parse as they do in the real build.
    for (auto &file : index.files) {
        if (!file.error.empty()) continue;
        try {
            duck::collectContainerNames(file.tokens, index.containerNames);
            duck::collectMacros(file.tokens, index.macros);
        } catch (const std::exception &error) {
            file.error = error.what();
        }
    }
    phase("collect container names and macros");

    std::vector<std::vector<Fragment>> fragments(index.files.size());
    duck::freezeSources(true);
    duck::parallelFor(index.files.size(), [&](size_t i) {
        auto &file = index.files[i];
        if (!file.searched) return;
        if (!file.tokens.empty()) {
            try {
                scanScope(file.tokens, 0, file.tokens.size(), "", i, fragments[i]);
            } catch (const std::exception &) {
            }
        }
        if (!file.error.empty() || file.tokens.empty()) return;
        try {
            file.unit = duck::parse(file.tokens, index.containerNames, index.macros);
            file.parsed = true;
        } catch (const std::exception &error) {
            file.error = error.what();
        }
    });
    duck::freezeSources(false);
    for (auto &found : fragments)
        for (auto &fragment : found) index.fragments.push_back(std::move(fragment));
    phase("scan and parse");
    for (auto &fragment : index.fragments)
        fragment.firstLine = leadingComments(index.files[fragment.file], fragment.line);
    return index;
}
} // namespace duckq
