#include "Output.h"
#include <algorithm>
#include <cstdio>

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

void printJson(std::ostream &out, const std::vector<Hit> &hits, Index &index) {
    out << "[";
    for (size_t i = 0; i < hits.size(); ++i) {
        const auto &h = hits[i];
        const auto &file = index.files[h.file];
        out << (i ? ",\n " : "\n ") << "{\"kind\": " << jsonString(kindWord(h.kind));
        if (!h.name.empty()) out << ", \"name\": " << jsonString(h.name);
        if (!h.note.empty()) out << ", \"note\": " << jsonString(h.note);
        out << ", \"module\": " << jsonString(file.module) << ", \"file\": " << jsonString(file.display)
            << ", \"line\": " << h.line << ", \"column\": " << h.column << ", \"endLine\": " << h.endLine
            << ", \"text\": " << jsonString(trimmed(index.lineText(h.file, h.line)));
        if (h.code) {
            std::string code;
            for (int line = h.firstLine; line <= h.endLine; ++line) code += index.lineText(h.file, line) + "\n";
            out << ", \"firstLine\": " << h.firstLine << ", \"code\": " << jsonString(code);
            if (!h.marked.empty()) {
                out << ", \"marked\": [";
                for (size_t k = 0; k < h.marked.size(); ++k) out << (k ? ", " : "") << h.marked[k];
                out << "]";
            }
        }
        out << "}";
    }
    out << (hits.empty() ? "]\n" : "\n]\n");
}
} // namespace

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
        return text + trimmed(index.lineText(h.file, h.line));
    };
    for (size_t i = 0; i < hits.size();) {
        const auto &h = hits[i];
        const auto &file = index.files[h.file];
        if (h.code) {
            out << file.display << ':' << h.line << ": " << kindWord(h.kind);
            if (!h.name.empty()) out << ' ' << h.name;
            if (!h.note.empty()) out << ' ' << h.note;
            // All of its lines, so that `in -` covers them too. It comes last.
            if (!h.parts.empty()) out << " (" << h.firstLine << '-' << h.endLine << ')';
            out << '\n';
            const int width = int(std::to_string(h.endLine).size());
            auto parts = h.parts;
            if (parts.empty()) parts.push_back({h.firstLine, h.endLine});
            for (size_t k = 0; k < parts.size(); ++k) {
                if (k) out << "  " << std::string(size_t(width), ' ') << " ...\n";
                for (int line = parts[k].line; line <= parts[k].endLine; ++line)
                    out << (std::binary_search(h.marked.begin(), h.marked.end(), line) ? "> " : "  ") << number(line, width) << " | "
                        << index.lineText(h.file, line) << '\n';
            }
            out << '\n';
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
            if (!printed) out << file.display << '-' << line << "-  " << index.lineText(h.file, line) << '\n';
        }
        i = end;
    }
}
} // namespace duckq
