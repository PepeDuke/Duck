#include "Edit.h"
#include "Places.h"
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <functional>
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

Omit the final argument or use - to read UTF-8 from stdin. Text that is not
UTF-8 is refused. --encoding utf16 or windows-1252 says what is piped in, and
saves it as UTF-8; --encoding raw keeps the bytes as they are. Indent as in the
source. Use --dry-run for a preview, --force to overwrite an entire file.
Write and append use exact paths. Existing .dk files can also be addressed
by unique suffix for line edits and replace. Use -p <project> to resolve
short names and functions. Functions select complete declaration lines,
without the comment above; before puts the text above that comment.
For before and after, --match selects the one line containing literal text.
Replace needs one exact match unless --all is given. It includes comments
and strings. An empty replacement removes the matched text.
)HELP";

// What piped text is in. Files are always written as UTF-8, except from Raw.
enum class Encoding : std::uint8_t { Utf8, Utf16, Windows1252, Raw };
Encoding encodingNamed(const std::string &name) {
    if (name == "utf8" || name == "utf-8") return Encoding::Utf8;
    if (name == "utf16" || name == "utf-16") return Encoding::Utf16;
    if (name == "windows-1252") return Encoding::Windows1252;
    if (name == "raw") return Encoding::Raw;
    throw Error("--encoding is utf8, utf16, windows-1252 or raw, not " + name);
}
// Where the first byte is that is not UTF-8, or npos.
size_t notUtf8(const std::string &text) {
    for (size_t i = 0; i < text.size();) {
        const auto lead = static_cast<unsigned char>(text[i]);
        const size_t length = lead < 0x80 ? 1 : lead >= 0xC2 && lead < 0xE0 ? 2 : lead >= 0xE0 && lead < 0xF0 ? 3 : lead >= 0xF0 && lead < 0xF5 ? 4 : 0;
        if (!length || i + length > text.size()) return i;
        for (size_t k = 1; k < length; ++k) {
            const auto next = static_cast<unsigned char>(text[i + k]);
            // The second byte also rules out overlong forms, surrogates and
            // what is above U+10FFFF.
            const unsigned low = k > 1 ? 0x80 : lead == 0xE0 ? 0xA0 : lead == 0xF0 ? 0x90 : 0x80;
            const unsigned high = k > 1 ? 0xBF : lead == 0xED ? 0x9F : lead == 0xF4 ? 0x8F : 0xBF;
            if (next < low || next > high) return i;
        }
        i += length;
    }
    return std::string::npos;
}
size_t lineAt(const std::string &text, size_t at) { return size_t(std::count(text.begin(), text.begin() + std::ptrdiff_t(at), '\n')) + 1; }
void append(std::string &out, std::uint32_t c) {
    if (c < 0x80) out += char(c);
    else if (c < 0x800) out += char(0xC0 | c >> 6), out += char(0x80 | (c & 63));
    else if (c < 0x10000) out += char(0xE0 | c >> 12), out += char(0x80 | (c >> 6 & 63)), out += char(0x80 | (c & 63));
    else out += char(0xF0 | c >> 18), out += char(0x80 | (c >> 12 & 63)), out += char(0x80 | (c >> 6 & 63)), out += char(0x80 | (c & 63));
}
std::string fromUtf16(const std::string &bytes) {
    if (bytes.size() % 2) throw Error("the text is not UTF-16: it has an odd number of bytes");
    const bool big = bytes.compare(0, 2, "\xFE\xFF") == 0, marked = big || bytes.compare(0, 2, "\xFF\xFE") == 0;
    auto unit = [&](size_t i) {
        const auto a = static_cast<unsigned char>(bytes[i]), b = static_cast<unsigned char>(bytes[i + 1]);
        return std::uint32_t(big ? a << 8 | b : b << 8 | a);
    };
    std::string out;
    for (size_t i = marked ? 2 : 0; i < bytes.size(); i += 2) {
        auto c = unit(i);
        if (c >= 0xD800 && c < 0xE000) {
            const auto next = c < 0xDC00 && i + 2 < bytes.size() ? unit(i + 2) : 0;
            if (next < 0xDC00 || next >= 0xE000) throw Error("the text is not UTF-16: half a character on line " + std::to_string(lineAt(out, out.size())));
            c = 0x10000 + ((c - 0xD800) << 10) + (next - 0xDC00);
            i += 2;
        }
        append(out, c);
    }
    return out;
}
std::string fromWindows1252(const std::string &bytes) {
    // 0x80 to 0x9F; the rest is as in Unicode. 0 is not used.
    static constexpr std::uint16_t special[32] = {0x20AC, 0, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0, 0x017D, 0,
                                                  0, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0, 0x017E, 0x0178};
    std::string out;
    bool ascii = true;
    for (const char byte : bytes) {
        std::uint32_t c = static_cast<unsigned char>(byte);
        ascii = ascii && c < 0x80;
        if (c >= 0x80 && c < 0xA0) c = special[c - 0x80];
        if (!c) throw Error("the text is not Windows-1252, see line " + std::to_string(lineAt(out, out.size())));
        append(out, c);
    }
    // Converting it again would turn each such character into two or three.
    if (!ascii && notUtf8(bytes) == std::string::npos) throw Error("the text is UTF-8 already, leave out --encoding");
    return out;
}
std::string decoded(std::string text, Encoding encoding) {
    const auto two = text.substr(0, 2);
    if (encoding == Encoding::Utf16) text = fromUtf16(text);
    if (encoding == Encoding::Windows1252) text = fromWindows1252(text);
    const auto zero = text.find('\0');
    if (encoding != Encoding::Utf16 && (zero != std::string::npos || two == "\xFF\xFE" || two == "\xFE\xFF"))
        throw Error("the text looks like UTF-16, so nothing was written; --encoding utf16 before the target converts it to UTF-8");
    if (zero != std::string::npos) throw Error("the text has a zero character on line " + std::to_string(lineAt(text, zero)) + ", so nothing was written");
    const auto bad = encoding == Encoding::Raw ? std::string::npos : notUtf8(text);
    if (bad == std::string::npos) return text;
    static const char digits[] = "0123456789ABCDEF";
    const auto byte = static_cast<unsigned char>(text[bad]);
    throw Error("line " + std::to_string(lineAt(text, bad)) + " of the text is not UTF-8 (byte 0x" + digits[byte >> 4] + digits[byte & 15] +
                "), so nothing was written\nduckq: note: piped text can be converted with --encoding windows-1252 before the target, if that is what it is; "
                "--encoding raw saves the bytes as they are");
}

struct Target {
    fs::path path;
    int first = 1, last = LastLine;
    int comment = 0; // The first line of a function's comment, when it has one above it.
    bool whole = true;
    std::optional<FileKey> key;
    std::function<void()> remember; // Keeps what had to be read, for the next duckq.
};

// The places a message is about, a line each.
std::string listed(const std::vector<std::string> &places) {
    constexpr size_t Most = 12;
    std::string text;
    for (size_t i = 0; i < std::min(places.size(), Most); ++i) text += "\n  " + places[i];
    if (places.size() > Most) text += "\n  and " + std::to_string(places.size() - Most) + " more";
    return text;
}
std::string trimmed(std::string text) {
    const auto first = text.find_first_not_of(" \t\r"), last = text.find_last_not_of(" \t\r");
    return first == std::string::npos ? "" : text.substr(first, last - first + 1);
}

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
    const auto selection = Selection::find(load, cwd);
    selection.needProject(load, cwd);
    Index index(selection, true);
    index.refresh();
    if (std::shared_ptr<Store> store = index.unsaved())
        target.remember = [store, path = index.indexFile()] { writeStore(path, *store); };
    index.view(false, cwd);
    reportUnread(index.project(), std::cerr);
    if (function) {
        if (name.find_first_of("*?/\\") != std::string::npos) throw Error("give an exact function name");
        const auto ranges = scopeRanges(name, cwd, index);
        if (ranges.size() != 1) {
            std::vector<std::string> places;
            for (const auto &r : ranges)
                places.push_back(index.files[r.file].display + ":" + std::to_string(r.line) + "-" + std::to_string(r.endLine) + "  " + trimmed(index.lineText(r.file, r.line)));
            throw Error(name + " is ambiguous, give one of these instead:" + listed(places));
        }
        const auto &range = ranges.front();
        target.path = fs::u8path(index.files[range.file].path);
        target.key = index.key(range.file);
        // Function targets are line based. Reject compact definitions that
        // share a line with their enclosing block or another declaration.
        // The lines come from the index and the tokens from the file as it
        // is, so the name must be there too.
        const auto written = name.substr(0, name.size() - 2);
        const auto last = written.substr(written.find_last_of(".~") + 1);
        index.need({range.file}, Index::Level::Tokens);
        bool complete = false;
        for (const auto &tokens : index.files[range.file].tokens) {
            int depth = 0;
            bool closed = false, parameters = false, named = false;
            for (const auto &token : tokens) {
                if (token.line < range.line || token.line > range.endLine) continue;
                const auto word = token.text.str();
                if (!token.string && (word.empty() || word == "\n" || word == "<eof>")) continue;
                if (closed) throw Error("function shares a line with other code, give a line range");
                if (token.string) continue;
                if (word == "(") parameters = true;
                else if (!parameters && word == last) named = true;
                if (word == "{") {
                    if (!parameters) throw Error("function shares a line with other code, give a line range");
                    ++depth;
                }
                if (word == "}" && --depth == 0) closed = true;
            }
            if (closed && named) complete = true;
        }
        if (!complete) throw Error("cannot isolate function, give a line range");
        target.whole = false;
        target.first = range.line;
        target.last = range.endLine;
        const auto &facts = index.files[range.file].facts;
        for (const auto &d : facts.declarations)
            if (d.line == range.line && d.endLine == range.endLine && d.firstLine < d.line) target.comment = d.firstLine;
    } else {
        const auto files = located({*place}, index);
        if (files.size() != 1) {
            const auto lines = place->kind == Place::Kind::File ? std::string() : name.substr(name.rfind(".dk") + 3);
            std::vector<std::string> places;
            for (const auto &file : files) {
                const auto at = fileOf(file, index);
                places.push_back((at < index.files.size() ? index.files[at].display : file.path.u8string()) + lines);
            }
            throw Error(name + " is ambiguous, give one of these instead:" + listed(places));
        }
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
    if (bytes.find('\0') != std::string::npos) throw Error(path.u8string() + " is not UTF-8 text, so it cannot be edited here");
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

// The line ending used around a place, for files that mix them.
std::string newlineAt(const std::string &text, size_t at) {
    auto end = text.find('\n', at);
    if (end == std::string::npos && at) end = text.rfind('\n', at - 1);
    return end != std::string::npos && end && text[end - 1] == '\r' ? "\r\n" : "\n";
}
// How many bytes at a place are `wanted`, whose lines end in \n whatever the
// ones here end in; npos when they are something else.
size_t matchAt(const std::string &text, size_t at, const std::string &wanted) {
    const auto start = at;
    for (const char c : wanted) {
        if (c == '\n' && at + 1 < text.size() && text[at] == '\r' && text[at + 1] == '\n') ++at;
        if (at >= text.size() || text[at] != c) return std::string::npos;
        ++at;
    }
    return at - start;
}

struct Change {
    size_t at, size;
    std::string text;
};
std::vector<std::string> linesOf(const std::string &text) {
    std::vector<std::string> lines;
    std::istringstream in(text);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
    }
    return lines;
}
// Prints the lines that change, those next to each other together.
void preview(const std::string &original, size_t bom, const std::vector<Change> &changes) {
    auto lineStart = [&](size_t at) {
        const auto before = at > bom ? original.rfind('\n', at - 1) : std::string::npos;
        return before == std::string::npos ? bom : before + 1;
    };
    size_t line = 1, counted = bom;
    for (size_t i = 0; i < changes.size();) {
        const auto first = lineStart(changes[i].at);
        auto from = first, end = first;
        std::string changed;
        do {
            changed.append(original, from, changes[i].at - from);
            changed += changes[i].text;
            from = end = changes[i].at + changes[i].size;
            // Up to the end of the line, unless whole lines were changed.
            if (lineStart(end) != end || (!changed.empty() && changed.back() != '\n')) {
                const auto next = original.find('\n', end);
                end = next == std::string::npos ? original.size() : next + 1;
            }
            ++i;
        } while (i < changes.size() && lineStart(changes[i].at) <= end);
        changed.append(original, from, end - from);
        auto before = linesOf(original.substr(first, end - first)), after = linesOf(changed);
        size_t same = 0;
        while (same < before.size() && same < after.size() && before[same] == after[same]) ++same;
        while (before.size() > same && after.size() > same && before.back() == after.back()) before.pop_back(), after.pop_back();
        line += size_t(std::count(original.begin() + std::ptrdiff_t(counted), original.begin() + std::ptrdiff_t(first), '\n'));
        counted = first;
        if (before.size() == same && after.size() == same) continue;
        std::cout << "@@ line " << line + same << " @@\n";
        for (size_t k = same; k < before.size(); ++k) std::cout << '-' << before[k] << '\n';
        for (size_t k = same; k < after.size(); ++k) std::cout << '+' << after[k] << '\n';
    }
}
} // namespace

int edit(const std::vector<std::string> &args, bool (*readInput)(std::string &)) {
    const auto &verb = args[1];
    LoadOptions load;
    std::optional<std::string> match;
    std::optional<Encoding> encoding;
    bool dry = false, force = false, all = false;
    size_t i = 2;
    for (; i < args.size(); ++i) {
        const auto &arg = args[i];
        if (arg == "--help" || arg == "-h") { std::cout << Help; return 0; }
        if (arg == "--dry-run") dry = true;
        else if (arg == "--encoding" && i + 1 < args.size()) encoding = encodingNamed(args[++i]);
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
        text = decoded(std::move(text), encoding.value_or(Encoding::Utf8));
        if (text.empty()) throw Error("supply text as an argument or pipe it in");
        if (replace && text.back() == '\n') {
            text.pop_back();
            if (!text.empty() && text.back() == '\r') text.pop_back();
        }
    } else {
        if (encoding) throw Error("--encoding is for text that is piped in");
        text = decoded(args[i], Encoding::Utf8);
        if (text == "--encoding" || text == "--dry-run" || text == "--force" || text == "--all" || text == "--match")
            throw Error("put options before the target, or pipe literal option text");
    }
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
    if (const auto bad = notUtf8(original); bad != std::string::npos)
        std::cerr << "duckq: note: line " << lineAt(original, bad) << " of " << path.u8string() << " was not UTF-8 before this edit\n";
    const size_t bom = original.compare(0, 3, "\xEF\xBB\xBF") == 0 ? 3 : 0;
    size_t start = bom, end = original.size();
    if (!target.whole) {
        std::vector<size_t> lines{bom};
        for (size_t at = bom; at < original.size(); ++at)
            if (original[at] == '\n' && at + 1 < original.size()) lines.push_back(at + 1);
        const int last = target.last == LastLine ? int(lines.size()) : target.last;
        if (bom == original.size() || target.first < 1 || last < target.first || size_t(last) > lines.size())
            throw Error(name + " is outside the file");
        start = lines[size_t((verb == "before" && !match && target.comment ? target.comment : target.first) - 1)];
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
        if (next < limit) {
            std::vector<std::string> places;
            for (auto from = at; from != std::string::npos && from < limit;) {
                const auto stop = std::min(original.find('\n', from), original.size());
                const auto begin = from ? original.rfind('\n', from - 1) + 1 : 0; // npos + 1 is 0.
                places.push_back("line " + std::to_string(lineAt(original, from)) + "  " + trimmed(original.substr(begin, stop - begin)));
                from = original.find(*match, stop);
            }
            throw Error("several matching lines in " + name + ", give more of the line or a line number:" + listed(places));
        }
    }
    std::vector<Change> changes;
    if (replace) {
        old = endings(old, "\n");
        for (auto at = start; at < end;) {
            const auto size = matchAt(original, at, old);
            if (size == std::string::npos || at + size > end) {
                ++at;
                continue;
            }
            changes.push_back({at, size, endings(text, newlineAt(original, at))});
            at += size;
        }
        if (changes.empty()) throw Error("no exact match in " + name);
        if (!all && changes.size() > 1) {
            std::vector<std::string> places;
            for (const auto &change : changes) {
                const auto line = lineAt(original, change.at);
                const auto begin = change.at ? original.rfind('\n', change.at - 1) + 1 : 0;
                places.push_back("line " + std::to_string(line) + "  " + trimmed(original.substr(begin, std::min(original.find('\n', change.at), original.size()) - begin)));
            }
            throw Error(std::to_string(changes.size()) + " matches in " + name + ", narrow the target or use replace --all:" + listed(places));
        }
    } else {
        if (verb == "before") end = start;
        if (verb == "after" || verb == "append") start = end;
        if (text.empty()) throw Error("empty input, use replace with an empty replacement to remove text");
        const auto newline = newlineAt(original, start);
        text = endings(text, newline);
        if (start > bom && original[start - 1] != '\n') text.insert(0, newline);
        if (text.back() != '\n' && (end < original.size() || start == end || target.whole || original.back() == '\n')) text += newline;
        changes.push_back({start, end - start, std::move(text)});
    }
    std::string changed;
    size_t kept = 0;
    for (const auto &change : changes) {
        changed.append(original, kept, change.at - kept);
        changed += change.text;
        kept = change.at + change.size;
    }
    changed.append(original, kept, std::string::npos);
    if (changed == original) { std::cout << path.u8string() << " unchanged\n"; return 0; }
    if (!dry) save(path, exists, original, changed);
    std::cout << path.u8string() << (dry ? " (preview)" : exists ? " updated" : " created");
    if (replace) std::cout << ", " << changes.size() << (changes.size() == 1 ? " replacement" : " replacements");
    std::cout << '\n';
    if (dry) preview(original, bom, changes);
    if (verb == "write" && target.comment)
        std::cerr << "duckq: note: the comment above " << name << " was kept, see line" << (target.comment == target.first - 1 ? " " : "s ") << target.comment
                  << (target.comment == target.first - 1 ? "" : "-" + std::to_string(target.first - 1)) << '\n';
    std::cout.flush();
    if (target.remember) target.remember();
    return 0;
}
} // namespace duckq
