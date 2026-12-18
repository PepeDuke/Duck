#include "Edit.h"
#include "Places.h"
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <random>
#include <sstream>
#include <stdexcept>

namespace duckq {
bool isEdit(const std::string &verb) {
    return verb == "write" || verb == "append" || verb == "before" || verb == "after" || verb == "replace";
}

namespace {
using Error = std::runtime_error;
constexpr auto Help = R"HELP(duckq edits one file at a time. Put options before the target.
  duckq write New.dk "Main() {}"
  duckq append Player.dk "// TODO"
  duckq before "Player.Update()" "    // Once per frame"
  duckq before --match "StartsWithOneRoom()" Player.dk "    // Test"
  duckq after Player.dk:8 "    int Lives = 3"
  duckq write Player.dk:8-9 "    float Speed = 3.0"
  duckq replace --dry-run "Player.Update()" "Speed += " "Speed -= "
  duckq replace --all Player.dk OldName NewName

Omit the final argument or use - to read UTF-8 from stdin. Indent as in the
source. Use --dry-run for a preview, --force to overwrite an entire file.
Write and append use exact paths. Existing .dk files can also be addressed
by unique suffix for line edits and replace. Use -p <project> to resolve
short names and functions. Functions select complete declaration lines.
For before and after, --match selects the one line containing literal text.
Replace needs one exact match unless --all is given. It includes comments
and strings. An empty replacement removes the matched text.
)HELP";

struct Target {
    fs::path path;
    int first = 1, last = LastLine;
    bool whole = true;
    std::optional<FileKey> key;
};

Target resolve(const std::string &name, const std::string &verb, const LoadOptions &load) {
    const auto cwd = fs::current_path();
    const bool function = name.size() > 2 && name.compare(name.size() - 2, 2, "()") == 0;
    auto place = Place::parse(name, cwd);
    Target target;
    target.path = writtenPath(name, cwd);
    if (!function) {
        if (place && name.back() == ':') throw Error("give the line number after the colon");
        if (!place) {
            if (!target.path.has_extension() || target.path.filename().u8string().find(':') != std::string::npos)
                throw Error("expected a file or function, see duckq write --help");
            return target; // An explicit path such as a .dkp or .qshot.
        }
        target.path = place->path;
        if (place->kind != Place::Kind::File) {
            const auto suffix = name.substr(name.rfind(".dk") + 4);
            if (place->column || suffix.find(':') != std::string::npos || suffix.front() == '0')
                throw Error("use positive line numbers without columns");
            target.whole = false;
            target.first = place->line;
            target.last = place->kind == Place::Kind::Line ? place->line : place->endLine;
        }
        if ((target.whole && (verb == "write" || verb == "append")) || fs::exists(target.path)) return target;
    }
    Index index(Selection::find(load, cwd), false);
    index.refresh();
    index.view(false, cwd);
    if (function) {
        if (name.find_first_of("*?/\\") != std::string::npos) throw Error("give an exact function name");
        const auto ranges = scopeRanges(name, cwd, index);
        if (ranges.size() != 1 || ranges.front().endLine == LastLine)
            throw Error(name + " is ambiguous, give file.dk:first-last instead");
        const auto &range = ranges.front();
        target.path = fs::u8path(index.files[range.file].path);
        target.key = index.key(range.file);
        // Function targets are line based. Reject compact definitions that
        // share a line with their enclosing block or another declaration.
        index.need({range.file}, Index::Level::Tokens);
        bool complete = false;
        for (const auto &tokens : index.files[range.file].tokens) {
            int depth = 0;
            bool closed = false, parameters = false;
            for (const auto &token : tokens) {
                if (token.line < range.line || token.line > range.endLine) continue;
                const auto word = token.text.str();
                if (!token.string && (word.empty() || word == "\n" || word == "<eof>")) continue;
                if (closed) throw Error("function shares a line with other code, give a line range");
                if (token.string) continue;
                if (word == "(") parameters = true;
                if (word == "{") {
                    if (!parameters) throw Error("function shares a line with other code, give a line range");
                    ++depth;
                }
                if (word == "}" && --depth == 0) closed = true;
            }
            if (closed) complete = true;
        }
        if (!complete) throw Error("cannot isolate function, give a line range");
        target.whole = false;
        target.first = range.line;
        target.last = range.endLine;
    } else {
        const auto files = located({*place}, index);
        if (files.size() != 1) throw Error(name + " is ambiguous, include its folder");
        target.path = files.front().path;
    }
    const auto file = fileOf(Place{Place::Kind::File, name, target.path}, index);
    if (file == index.files.size() || !index.files[file].searched) throw Error("outside the selected project, give an explicit path");
    return target;
}

std::string read(const fs::path &path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw Error("cannot read " + path.u8string());
    std::string bytes;
    char buffer[16384];
    while (in.read(buffer, sizeof buffer)) bytes.append(buffer, sizeof buffer);
    if (in.bad() || !in.eof()) throw Error("read failed for " + path.u8string());
    bytes.append(buffer, size_t(in.gcount()));
    if (bytes.find('\0') != std::string::npos) throw Error("expected a UTF-8 text file");
    return bytes;
}

// Publish a complete sibling file. A hard link for creation fails if another
// writer got there first. Recheck existing contents immediately before rename.
void save(const fs::path &path, bool exists, const std::string &original, const std::string &changed) {
    auto temp = path;
    temp += ".duckq-" + std::to_string(std::random_device{}()) + ".tmp";
#ifdef _WIN32
    std::FILE *out = nullptr;
    _wfopen_s(&out, temp.c_str(), L"wbx");
#else
    auto *out = std::fopen(temp.c_str(), "wbx");
#endif
    if (!out) throw Error("cannot create temporary file beside " + path.u8string());
    struct Cleanup {
        fs::path path;
        ~Cleanup() { std::error_code ec; fs::remove(path, ec); }
    } cleanup{temp};
    const auto written = std::fwrite(changed.data(), 1, changed.size(), out);
    if (std::fclose(out) || written != changed.size()) throw Error("could not finish writing " + path.u8string());
    if (!exists) {
        fs::create_hard_link(temp, path);
        return;
    }
    fs::permissions(temp, fs::status(path).permissions());
    if (fs::is_symlink(path) || read(path) != original) throw Error("file changed while editing, retry");
    fs::rename(temp, path);
}

std::string endings(const std::string &text, const std::string &newline) {
    std::string result;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n') continue;
        if (text[i] == '\n') result += newline;
        else result += text[i];
    }
    return result;
}

void preview(const std::string &a, const std::string &b) {
    size_t start = 0, line = 1;
    for (size_t i = 0; i < std::min(a.size(), b.size()) && a[i] == b[i]; ++i)
        if (a[i] == '\n') start = i + 1, ++line;
    size_t endA = a.size(), endB = b.size();
    while (endA > start && endB > start && a[endA - 1] == b[endB - 1]) --endA, --endB;
    // Keep only suffixes that start on a line boundary in both versions.
    while (endA < a.size() && ((endA && a[endA - 1] != '\n') || (endB && b[endB - 1] != '\n'))) ++endA, ++endB;
    auto show = [&](char sign, const std::string &s, size_t end) {
        std::istringstream lines(s.substr(start, end - start));
        for (std::string text; std::getline(lines, text);) {
            if (!text.empty() && text.back() == '\r') text.pop_back();
            std::cout << sign << text << '\n';
        }
    };
    std::cout << "@@ line " << line << " @@\n";
    show('-', a, endA);
    show('+', b, endB);
}
} // namespace

int edit(const std::vector<std::string> &args, bool (*readInput)(std::string &)) {
    const auto &verb = args[1];
    LoadOptions load;
    std::optional<std::string> match;
    bool dry = false, force = false, all = false;
    size_t i = 2;
    for (; i < args.size(); ++i) {
        const auto &arg = args[i];
        if (arg == "--help" || arg == "-h") { std::cout << Help; return 0; }
        if (arg == "--dry-run") dry = true;
        else if (arg == "--match" && (verb == "before" || verb == "after") && i + 1 < args.size()) {
            match = args[++i];
            if (match->empty() || match->find_first_of("\r\n") != std::string::npos) throw Error("--match needs text on one line");
        } else if (arg == "--force" && verb == "write") force = true;
        else if (arg == "--all" && verb == "replace") all = true;
        else if ((arg == "-p" || arg == "--project") && i + 1 < args.size()) load.project = fs::u8path(args[++i]);
        else if (!arg.empty() && arg.front() == '-') throw Error("unexpected option " + arg);
        else break;
    }
    const bool replace = verb == "replace";
    const size_t required = replace ? 2 : 1;
    if (args.size() - i < required || args.size() - i > required + 1)
        throw Error("expected a target" + std::string(replace ? ", old text" : "") + " and new text, see duckq write --help");
    const auto name = args[i++];
    auto old = replace ? args[i++] : std::string();
    if (replace && old.empty()) throw Error("old text cannot be empty");
    std::string text;
    if (i == args.size() || args[i] == "-") {
        if (!readInput(text) || text.empty()) throw Error("supply text as an argument or pipe it in");
        if (replace && text.back() == '\n') {
            text.pop_back();
            if (!text.empty() && text.back() == '\r') text.pop_back();
        }
    } else {
        text = args[i];
        if (text == "--dry-run" || text == "--force" || text == "--all" || text == "--match")
            throw Error("put options before the target, or pipe literal option text");
    }
    if (text.find('\0') != std::string::npos) throw Error("expected UTF-8 text");
    const auto target = resolve(name, verb, load);
    const auto &path = target.path;
    const bool exists = fs::exists(path);
    if (verb == "append" && !target.whole) throw Error("append needs a file, use after for lines");
    if (force && !target.whole) throw Error("--force only applies to a whole file");
    if (!exists && !(verb == "write" && target.whole)) throw Error("no file " + path.u8string());
    if (exists && verb == "write" && target.whole && !force) throw Error("file exists, use write --force to overwrite");
    if (fs::is_symlink(path) || (exists && !fs::is_regular_file(path))) throw Error("expected a regular file");
    if (exists && fs::hard_link_count(path) > 1) throw Error("cannot safely replace a file with multiple hard links");
    const auto original = exists ? read(path) : std::string();
    if (target.key && fileKey(path.u8string()) != *target.key) throw Error("source changed, retry");
    const size_t bom = original.compare(0, 3, "\xEF\xBB\xBF") == 0 ? 3 : 0;
    const std::string newline = original.find("\r\n") == std::string::npos ? "\n" : "\r\n";
    text = endings(text, newline);
    size_t start = bom, end = original.size();
    if (!target.whole) {
        std::vector<size_t> lines{bom};
        for (size_t at = bom; at < original.size(); ++at)
            if (original[at] == '\n' && at + 1 < original.size()) lines.push_back(at + 1);
        const int last = target.last == LastLine ? int(lines.size()) : target.last;
        if (bom == original.size() || target.first < 1 || last < target.first || size_t(last) > lines.size())
            throw Error(name + " is outside the file");
        start = lines[size_t(target.first - 1)];
        if (size_t(last) < lines.size()) end = lines[size_t(last)];
    }
    if (match) {
        const auto at = original.find(*match, start);
        if (at == std::string::npos || at >= end) throw Error("no matching line in " + name);
        const auto limit = end;
        const auto lineEnd = original.find('\n', at);
        end = std::min(end, lineEnd == std::string::npos ? original.size() : lineEnd + 1);
        const auto next = original.find(*match, end);
        const auto previous = at ? original.rfind('\n', at - 1) : std::string::npos;
        start = previous == std::string::npos ? bom : previous + 1;
        if (next < limit) throw Error("several matching lines in " + name);
    }
    size_t count = 0;
    if (replace) {
        old = endings(old, newline);
        std::string result;
        size_t from = start;
        for (;;) {
            const auto at = original.find(old, from);
            if (at == std::string::npos || at + old.size() > end) break;
            result.append(original, from, at - from);
            result += text;
            from = at + old.size();
            ++count;
        }
        if (!count) throw Error("no exact match in " + name);
        if (!all && count > 1) throw Error(std::to_string(count) + " matches in " + name + ", narrow the target or use replace --all");
        result.append(original, from, end - from);
        text = std::move(result);
    } else {
        if (verb == "before") end = start;
        if (verb == "after" || verb == "append") start = end;
        if (text.empty()) throw Error("empty input, use replace with an empty replacement to remove text");
        if (start > bom && original[start - 1] != '\n') text.insert(0, newline);
        if (text.back() != '\n' && (end < original.size() || start == end || target.whole || original.back() == '\n')) text += newline;
    }
    const auto changed = original.substr(0, start) + text + original.substr(end);
    if (changed == original) { std::cout << path.u8string() << " unchanged\n"; return 0; }
    if (!dry) save(path, exists, original, changed);
    std::cout << path.u8string() << (dry ? " (preview)" : exists ? " updated" : " created");
    if (replace) std::cout << ", " << count << (count == 1 ? " replacement" : " replacements");
    std::cout << '\n';
    if (dry) preview(original.substr(bom), changed.substr(bom));
    return 0;
}
} // namespace duckq
