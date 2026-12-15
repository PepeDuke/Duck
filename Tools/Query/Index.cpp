#include "Index.h"
#include "Workers.h"
#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <ostream>
#include <sstream>

namespace duckq {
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

bool wildcard(const std::string &pattern, const std::string &text) {
    // Iterative glob with backtracking to the last star.
    size_t p = pattern.compare(0, 3, LeadingWildcard) == 0 ? 1 : 0, t = 0, star = std::string::npos, mark = 0;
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

void Filter::name(const std::string &written) {
    auto last = written.substr(0, written.find('$')); // What the compiler adds to a name is in no source.
    if (const auto dot = last.rfind('.'); dot != std::string::npos) last.erase(0, dot + 1);
    if (last.compare(0, 3, LeadingWildcard) == 0) last.erase(0, 1);
    auto part = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; };
    for (size_t i = 0; i < last.size();) {
        if (!part(last[i])) {
            ++i;
            continue;
        }
        const size_t start = i;
        while (i < last.size() && part(last[i])) ++i;
        auto text = last.substr(start, i - start);
        const bool cut = (start && last[start - 1] == '*') || (i < last.size() && last[i] == '*');
        if (text != "_" || cut) words.push_back({std::move(text), !cut});
    }
}

namespace {
std::string message(std::exception_ptr failure) {
    try {
        std::rethrow_exception(failure);
    } catch (const std::exception &error) {
        return error.what();
    } catch (...) {
        return "unknown error";
    }
}
size_t threads() {
    return std::clamp<size_t>(std::thread::hardware_concurrency(), 2, 8); // More only wait for each other.
}
std::string lower(std::string_view text) {
    std::string out(text);
    for (auto &c : out) c = char(std::tolower(static_cast<unsigned char>(c)));
    return out;
}
} // namespace

Index::Index(Selection selection, bool cache)
    : selection(std::move(selection)), cache(cache && !this->selection.folder.empty()) {}

void Index::phase(const char *name) {
    const auto now = std::chrono::steady_clock::now();
    if (timings)
        *timings << "duckq: " << name << ": " << double(std::chrono::duration_cast<std::chrono::microseconds>(now - last).count()) / 1000
                 << " ms (" << lexedFiles << " files lexed, " << parsedFiles << " parsed)\n";
    last = now;
}

void Index::refresh() {
    last = std::chrono::steady_clock::now();
    lexedFiles = parsedFiles = 0;
    std::unordered_map<std::string, Facts> stored;
    std::unordered_map<std::string, std::string> storedDefines; // What those facts were made with.
    if (!started) {
        Store store;
        if (cache && readStore(selection.indexFile(), store)) {
            if (!Plan::load(store.plan, selection.identity(), plan)) plan = {};
            for (auto &file : store.files)
                if (file.facts) stored.emplace(std::move(file.path), std::move(file.facts));
            for (const auto &file : plan.files) storedDefines.emplace(file.path, file.defines);
        }
        phase("read the index");
    }
    const bool replan = plan.files.empty() || !plan.current();
    if (replan) {
        // Made first: a new folder changes the one it is in, which a plain
        // folder search watches.
        if (cache) {
            std::error_code error;
            const auto folder = selection.indexFile().parent_path();
            fs::create_directories(folder, error);
            if (const auto ignore = folder / ".gitignore"; !fs::exists(ignore, error)) std::ofstream(ignore) << "*\n";
        }
        plan = Plan::read(selection);
        planChanged = true;
    }
    phase(replan ? "read projects" : "check projects");

    if (replan || !started) {
        std::unordered_map<std::string, size_t> old;
        for (size_t i = 0; i < files.size(); ++i) old.emplace(files[i].path, i);
        std::vector<SourceFile> next(plan.files.size());
        for (size_t i = 0; i < next.size(); ++i) {
            const auto &path = plan.files[i].path;
            if (const auto at = old.find(path); at != old.end()) next[i] = std::move(files[at->second]);
            next[i].path = path;
            if (const auto at = stored.find(path); at != stored.end()) {
                const auto defines = storedDefines.find(path);
                if (defines != storedDefines.end() && defines->second == plan.files[i].defines) {
                    next[i].facts = at->second;
                    next[i].key = at->second.key();
                    next[i].defines = plan.files[i].defines;
                }
            }
        }
        files = std::move(next);
    }

    // A key is taken before its file is read: if the file changes in between,
    // the next query sees a newer one and reads it again.
    std::vector<FileKey> keys(files.size());
    duck::parallelFor(files.size(), [&](size_t i) { keys[i] = fileKey(files[i].path); }, threads());
    std::unordered_map<std::string, size_t> missing;
    for (size_t i = 0; i < files.size(); ++i) {
        auto &file = files[i];
        if (file.facts && file.key == keys[i] && file.defines == plan.files[i].defines) continue;
        SourceFile fresh;
        fresh.path = file.path;
        fresh.key = keys[i];
        fresh.defines = plan.files[i].defines;
        fresh.changed = true;
        file = std::move(fresh);
        missing.emplace(file.path, i);
    }
    phase("check files");
    if (started && missing.empty() && !replan) return;
    started = true;

    if (!missing.empty() && cache) borrowBuildFacts(std::move(missing));
    // Macros are kept as syntax, so the files defining any are always lexed.
    std::vector<size_t> batch;
    for (auto &file : files) file.loaded = SIZE_MAX; // The last refresh's loader goes.
    for (size_t i = 0; i < files.size(); ++i)
        if (!files[i].facts || files[i].facts.has(DefinesMacros)) batch.push_back(i);
    loader = batch.empty() ? nullptr : lex(batch);
    phase("lex files");

    containerNames.clear();
    macros.clear();
    for (const auto &file : files)
        for (const auto &name : file.facts.containerNames) containerNames.emplace(file.facts.text(name));
    if (loader) {
        macros = loader->inputs.macros;
        loader->inputs.containerNames = containerNames;
    }
    environment = Environment(containerNames, macros);
    for (auto &file : files) file.held = SourceFile::Held::Unknown;
    phase("collect container names and macros");
}

// A build may have left facts for files the index lacks (see duckc's
// --query-facts). They are used when they are from the same file version. The
// flags of the build don't matter: it leaves out every file that tests one.
void Index::borrowBuildFacts(std::unordered_map<std::string, size_t> missing) {
    for (const auto &build : plan.buildFolders) {
        std::error_code error;
        for (const auto &profile : fs::directory_iterator(fs::u8path(build), error)) {
            if (missing.empty()) return;
            if (!profile.is_directory(error)) continue;
            for (const auto &item : fs::directory_iterator(profile.path(), error)) {
                if (item.path().extension() != ".dkqi") continue;
                Store store;
                if (!readStore(item.path(), store)) continue;
                for (const auto &stored : store.files) {
                    const auto at = missing.find(stored.path);
                    if (at == missing.end() || !stored.facts || stored.facts.key() != files[at->second].key) continue;
                    files[at->second].facts = stored.facts;
                    missing.erase(at);
                }
            }
        }
    }
}

std::unique_ptr<duck::Frontend> Index::lex(const std::vector<size_t> &batch) {
    std::vector<duck::InputFile> inputs;
    std::unordered_map<std::string, std::shared_ptr<const duck::Defines>> parsed; // Most files share one set.
    for (const auto i : batch) {
        inputs.push_back({files[i].path});
        if (files[i].defines.empty()) continue;
        auto &defines = parsed[files[i].defines];
        if (!defines) {
            duck::Defines values;
            std::istringstream lines(files[i].defines);
            for (std::string line; std::getline(lines, line);) duck::addDefine(values, line);
            defines = std::make_shared<const duck::Defines>(std::move(values));
        }
        inputs.back().defines = defines;
    }
    duck::FrontendOptions options;
    options.tolerant = true;
    options.workers = threads();
    // Runs on the loading threads, until lexAll returns; each call touches
    // only its own file.
    options.lexed = [this, &batch](size_t k, const duck::SourceFile &source, const std::string &text) {
        auto &file = files[batch[k]];
        if (file.facts) return;
        file.facts = lexicalFacts(file.key, text, source.tokens, source.comments, source.branches, "");
    };
    auto front = std::make_unique<duck::Frontend>(std::move(inputs), fs::path(), std::move(options));
    duck::SourceTexts texts;
    front->lexAll(texts);
    for (size_t k = 0; k < batch.size(); ++k) {
        auto &file = files[batch[k]];
        auto text = std::move(texts[file.path]);
        file.loaded = k;
        file.collectError.clear();
        if (front->failure(k)) {
            auto &source = front->inputs.sources[k];
            // Without tokens the file did not lex; with them, only what it
            // declares clashes with another file.
            if (source.tokens.empty()) {
                if (!file.facts.has(LexFailed)) {
                    file.facts = lexicalFacts(file.key, text, source.tokens, source.comments, source.branches, message(front->failure(k)));
                    file.changed = true;
                }
            } else file.collectError = message(front->failure(k));
        }
        setText(file, std::move(text));
    }
    lexedFiles += batch.size();
    return front;
}

void Index::view(bool references, const fs::path &workingFolder) {
    modules = references ? plan.modules : plan.ownModules;
    std::error_code error;
    const auto canonical = fs::weakly_canonical(workingFolder, error);
    auto prefix = (error ? workingFolder : canonical).generic_u8string();
    if (!prefix.empty() && prefix.back() != '/') prefix += '/';
    for (size_t i = 0; i < files.size(); ++i) {
        const auto &planned = plan.files[i];
        auto &file = files[i];
        const bool own = !planned.ownModule.empty() || selection.projects.empty();
        file.searched = planned.role == FileRole::Source && (own || references);
        file.module = references ? planned.module : planned.ownModule;
        file.display = fs::u8path(file.path).generic_u8string();
        if (file.display.compare(0, prefix.size(), prefix) == 0) file.display.erase(0, prefix.size());
    }
}

bool Index::parsedFactsHold(SourceFile &file) const {
    if (file.held == SourceFile::Held::Unknown)
        file.held = file.facts.has(Parsed) && file.facts.environment() == environment.seenBy(file.facts.nameHashes)
                        ? SourceFile::Held::Yes : SourceFile::Held::No;
    return file.held == SourceFile::Held::Yes;
}

bool Index::mayMatch(size_t index, const Filter &filter, bool ignoreCase) {
    auto &file = files[index];
    const auto &facts = file.facts;
    if (facts.has(LexFailed)) return true; // Nothing is known of its code.
    // A macro call stands for code in another file, so its file can match
    // anything a macro body does.
    if (environment.hasMacros())
        for (const auto name : facts.nameHashes)
            if (environment.macro(name)) return true;
    for (const auto &word : filter.words) {
        if (word.whole && !ignoreCase) {
            if (!std::binary_search(facts.nameHashes.begin(), facts.nameHashes.end(), hashText(word.text))) return false;
            continue;
        }
        const auto wanted = ignoreCase ? lower(word.text) : word.text;
        bool found = false;
        for (const auto &name : facts.names) {
            const auto text = facts.text(name);
            if (text.size() < wanted.size()) continue;
            if (ignoreCase ? lower(text).find(wanted) != std::string::npos : text.find(wanted) != std::string_view::npos) {
                found = true;
                break;
            }
        }
        if (!found) return false;
    }
    if (!filter.kinds.empty() && parsedFactsHold(file) && !facts.has(ParseFailed) && !facts.has(ParsedPartly))
        for (const auto &kinds : filter.kinds)
            if (!(facts.statementKinds() & kinds.statements) && !(facts.expressionKinds() & kinds.expressions)) return false;
    return true;
}

void Index::need(const std::vector<size_t> &wanted, Level level) {
    // Files whose tokens are in memory, by their place in the loader, and
    // those to lex first.
    struct Item { size_t file, place; bool parse; };
    std::vector<Item> ready, unread;
    for (const auto i : wanted) {
        auto &file = files[i];
        if (file.facts.has(LexFailed)) continue;
        const bool held = parsedFactsHold(file);
        const bool tree = !file.units.empty() && file.unitEnvironment == environment.seenBy(file.facts.nameHashes);
        const bool parse = !held || (level == Level::Tree && !tree && !file.facts.has(ParseFailed));
        if (!parse && (level != Level::Tokens || !file.tokens.empty())) continue;
        if (file.loaded != SIZE_MAX) ready.push_back({i, file.loaded, parse});
        else unread.push_back({i, unread.size(), parse});
    }

    auto run = [&](duck::Frontend &front, const std::vector<Item> &items) {
        std::vector<char> chosen(front.inputs.sources.size());
        bool any = false;
        for (const auto &item : items)
            if (item.parse && files[item.file].collectError.empty()) {
                chosen[item.place] = any = true;
                ++parsedFiles;
            }
        std::vector<duck::ParsedSource> parsed(chosen.size());
        if (any) parsed = front.parseAll(false, chosen, level == Level::Tokens);
        duck::parallelFor(items.size(), [&](size_t k) {
            const auto &item = items[k];
            auto &file = files[item.file];
            if (level == Level::Tokens) {
                auto &source = front.inputs.sources[item.place];
                file.tokens.clear();
                file.tokens.push_back(std::move(source.tokens));
                for (auto &other : source.branches.others) file.tokens.push_back(std::move(other));
                if (!source.branches.directives.empty()) file.tokens.push_back(std::move(source.branches.directives));
            }
            if (level == Level::Tokens || chosen[item.place]) file.loaded = SIZE_MAX; // The loader's tokens are gone.
            if (!item.parse) return;
            const auto seen = environment.seenBy(file.facts.nameHashes);
            auto error = file.collectError;
            file.units.clear();
            if (auto &own = parsed[item.place]; error.empty()) {
                if (own.failure) error = message(own.failure);
                else {
                    if (own.othersFailure) error = message(own.othersFailure);
                    file.units.push_back(std::move(own.unit));
                }
                for (auto &other : own.others) file.units.push_back(std::move(other));
                file.unitEnvironment = seen;
            }
            if (file.held == SourceFile::Held::Yes) return;
            std::vector<const duck::Program *> units;
            for (const auto &unit : file.units) units.push_back(&unit);
            file.facts = parsedFacts(file.facts, file.text, units, error, seen);
            file.held = SourceFile::Held::Yes;
            file.changed = true;
        });
    };
    if (!ready.empty()) run(*loader, ready);
    if (!unread.empty()) {
        std::vector<size_t> batch;
        for (const auto &item : unread) batch.push_back(item.file);
        const auto front = lex(batch);
        front->inputs.containerNames = containerNames;
        front->inputs.macros = macros;
        run(*front, unread);
        for (const auto i : batch) files[i].loaded = SIZE_MAX;
    }
}

void Index::setText(SourceFile &file, std::string text) {
    file.text = std::move(text);
    file.hasText = true;
    file.lineStarts.clear();
}
void Index::loadText(SourceFile &file) {
    if (!file.hasText) {
        std::ifstream in(fs::u8path(file.path), std::ios::binary);
        std::ostringstream out;
        out << in.rdbuf();
        auto text = out.str();
        if (text.compare(0, 3, "\xEF\xBB\xBF") == 0) text.erase(0, 3);
        setText(file, std::move(text));
    }
    if (!file.lineStarts.empty()) return;
    file.lineStarts.push_back(0);
    for (size_t at = 0; (at = file.text.find('\n', at)) != std::string::npos && ++at < file.text.size();) file.lineStarts.push_back(at);
}
int Index::lineCount(size_t index) {
    loadText(files[index]);
    return int(files[index].lineStarts.size());
}
std::string Index::lineText(size_t index, int line) {
    auto &file = files[index];
    loadText(file);
    const int count = int(file.lineStarts.size());
    if (line < 1 || line > count) return {};
    const size_t start = file.lineStarts[size_t(line - 1)];
    size_t end = line < count ? file.lineStarts[size_t(line)] : file.text.size();
    while (end > start && (file.text[end - 1] == '\n' || file.text[end - 1] == '\r')) --end;
    return file.text.substr(start, end - start);
}

std::unique_ptr<Store> Index::unsaved() {
    bool changed = planChanged;
    for (const auto &file : files) changed = changed || file.changed;
    if (!cache || !changed) return nullptr;
    auto store = std::make_unique<Store>();
    store->plan = plan.save(selection.identity());
    for (auto &file : files) {
        if (file.facts) store->files.push_back({file.path, file.facts}); // Shares the memory.
        file.changed = false;
    }
    planChanged = false;
    return store;
}

void Index::trim() {
    constexpr size_t KeptText = 32 << 20; // Bytes of source whose trees stay; a tree is some thirty times larger.
    loader.reset();
    size_t total = 0;
    for (auto &file : files) {
        file.loaded = SIZE_MAX;
        if (!file.units.empty() || !file.tokens.empty()) total += file.text.size();
    }
    if (total <= KeptText) return;
    for (auto &file : files) {
        file.units.clear();
        file.tokens = {};
        file.text = {};
        file.lineStarts = {};
        file.hasText = false;
    }
}
} // namespace duckq
