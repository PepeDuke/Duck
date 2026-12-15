#include "Output.h"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <sstream>

namespace duckq {
namespace {
std::string trimmed(const std::string &s) {
    const auto first = s.find_first_not_of(" \t");
    if (first == std::string::npos) return {};
    return s.substr(first);
}
// A hit that names a declaration shows what kind it is; a hit inside code
// (a match, a use, a string, a comment) shows only the line.
bool declaration(HitKind kind) {
    return kind != HitKind::Code && kind != HitKind::Text && kind != HitKind::Comment && kind != HitKind::Use;
}
std::string number(int value, int width) {
    auto text = std::to_string(value);
    return std::string(size_t(std::max(0, width - int(text.size()))), ' ') + text;
}

// " (#if MCP, off)" for code that this project, or some of it, does not compile.
std::string condition(const Hit &h, const Index &index) {
    const auto &facts = index.files[h.file].facts;
    const auto *branch = facts.branchAt(h.line, h.column);
    if (!branch) return {};
    return " (" + std::string(facts.text(branch->condition)) + (branch->state == duck::Branch::Off ? ", off)" : ")");
}

constexpr size_t LongLine = 240;

// At most LongLine bytes of a line around a column, with … where some are missing.
std::string cut(const std::string &text, int column) {
    if (text.size() <= LongLine) return text;
    const size_t at = std::min(size_t(std::max(1, column)) - 1, text.size());
    size_t from = at > LongLine * 2 / 3 ? at - LongLine / 3 : 0;
    size_t to = std::min(text.size(), from + LongLine);
    auto inside = [&](size_t i) { return i < text.size() && (static_cast<unsigned char>(text[i]) & 0xC0) == 0x80; }; // Of one UTF-8 character.
    while (from && inside(from)) --from;
    while (inside(to)) --to;
    return (from ? "…" : "") + text.substr(from, to - from) + (to < text.size() ? "…" : "");
}
// "Game/Player.dk:15: method Player.Update (12-40)" and its lines. Stops early
// once it has written `enough` characters.
void printCode(std::ostream &out, const Hit &h, Index &index, const OutputOptions &options, size_t enough = SIZE_MAX) {
    out << index.files[h.file].display << ':' << h.line << ": " << kindWord(h.kind);
    if (!h.name.empty()) out << ' ' << h.name;
    if (!h.note.empty()) out << ' ' << h.note;
    out << condition(h, index);
    // All of its lines, so that `in -` covers them too. It comes last.
    if (h.partial) out << " (" << h.firstLine << '-' << h.endLine << ')';
    out << '\n';
    if (h.partial && h.parts.empty()) return; // Only the heading.
    const int width = int(std::to_string(h.endLine).size());
    const std::vector<Hit::Part> all{{h.firstLine, h.endLine}};
    const auto &parts = h.partial ? h.parts : all;
    size_t written = 0;
    auto mark = h.marked.begin();
    for (size_t k = 0; k < parts.size(); ++k) {
        if (k && !h.outline) out << "  " << std::string(size_t(width), ' ') << " ...\n";
        for (int line = parts[k].line; line <= parts[k].endLine; ++line) {
            while (mark != h.marked.end() && mark->line < line) ++mark;
            const bool marked = mark != h.marked.end() && mark->line == line;
            auto text = index.lineText(h.file, line);
            if (options.cutCode && !h.asked) text = cut(text, marked ? mark->column : 1);
            out << (marked ? "> " : "  ") << number(line, width) << " | " << text << '\n';
            if ((written += text.size() + size_t(width) + 6) > enough) return;
        }
    }
    out << '\n';
}

void printJson(std::ostream &out, const std::vector<Hit> &hits, Index &index) {
    out << "[";
    for (size_t i = 0; i < hits.size(); ++i) {
        const auto &h = hits[i];
        const auto &file = index.files[h.file];
        out << (i ? ",\n " : "\n ") << "{\"kind\": " << jsonString(kindWord(h.kind));
        if (!h.name.empty()) out << ", \"name\": " << jsonString(h.name);
        if (!h.note.empty()) out << ", \"note\": " << jsonString(h.note);
        if (const auto *branch = file.facts.branchAt(h.line, h.column)) {
            out << ", \"condition\": " << jsonString(std::string(file.facts.text(branch->condition)));
            if (branch->state == duck::Branch::Off) out << ", \"compiled\": false";
        }
        out << ", \"module\": " << jsonString(file.module) << ", \"file\": " << jsonString(file.display)
            << ", \"line\": " << h.line << ", \"column\": " << h.column << ", \"endLine\": " << h.endLine
            << ", \"text\": " << jsonString(trimmed(index.lineText(h.file, h.line)));
        if (h.code) {
            std::string code;
            for (int line = h.firstLine; line <= h.endLine; ++line) code += index.lineText(h.file, line) + "\n";
            out << ", \"firstLine\": " << h.firstLine << ", \"code\": " << jsonString(code);
            if (!h.marked.empty()) {
                out << ", \"marked\": [";
                for (size_t k = 0; k < h.marked.size(); ++k) out << (k ? ", " : "") << h.marked[k].line;
                out << "]";
            }
        }
        out << "}";
    }
    out << (hits.empty() ? "]\n" : "\n]\n");
}
} // namespace

size_t printedSize(const Hit &hit, Index &index, const OutputOptions &options, size_t enough) {
    std::ostringstream out;
    if (hit.code) printCode(out, hit, index, options, enough);
    else print(out, {hit}, index, options);
    return out.str().size();
}

std::string jsonString(const std::string &text) {
    std::string out = "\"";
    for (unsigned char c : text) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buffer[8];
                std::snprintf(buffer, sizeof buffer, "\\u%04x", c);
                out += buffer;
            } else out += char(c);
        }
    }
    return out + "\"";
}

void print(std::ostream &out, const std::vector<Hit> &hits, Index &index, const OutputOptions &options) {
    if (options.count) {
        out << hits.size() << '\n';
        return;
    }
    if (options.json) {
        printJson(out, hits, index);
        return;
    }
    auto lineOf = [&](const Hit &h) {
        const auto &file = index.files[h.file];
        std::string text = file.display + ':' + std::to_string(h.line) + ':' + std::to_string(h.column) + ": ";
        if (declaration(h.kind)) text += std::string(kindWord(h.kind)) + "  ";
        const auto whole = index.lineText(h.file, h.line);
        const auto code = trimmed(whole);
        const auto mark = condition(h, index);
        return text + (options.cutLines ? cut(code, h.column - int(whole.size() - code.size())) : code) + (mark.empty() ? "" : " " + mark);
    };
    for (size_t i = 0; i < hits.size();) {
        const auto &h = hits[i];
        const auto &file = index.files[h.file];
        if (h.code) {
            printCode(out, h, index, options);
            ++i;
            continue;
        }
        if (!options.context) {
            out << lineOf(h) << '\n';
            ++i;
            continue;
        }
        // grep -C style: hits whose context touches print as one group, and
        // a line is printed once, as a hit when it is one.
        size_t end = i + 1;
        while (end < hits.size() && !hits[end].code && hits[end].file == h.file &&
               hits[end].line - options.context <= hits[end - 1].line + options.context + 1)
            ++end;
        if (i) out << "--\n";
        const int from = std::max(1, h.line - options.context);
        const int to = std::min(index.lineCount(h.file), hits[end - 1].line + options.context);
        size_t next = i;
        for (int line = from; line <= to; ++line) {
            bool printed = false;
            while (next < end && hits[next].line == line) {
                if (!printed) out << lineOf(hits[next]) << '\n';
                printed = true;
                ++next;
            }
            if (!printed) out << file.display << '-' << line << "-  " << (options.cutLines ? cut(index.lineText(h.file, line), 1) : index.lineText(h.file, line)) << '\n';
        }
        i = end;
    }
}
} // namespace duckq
