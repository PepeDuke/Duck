#include "Places.h"
#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <tuple>

namespace duckq {
namespace {
constexpr int Around = 10; // Lines shown on each side of a line outside every function.
// For read(). Of Hellfeather's functions nine in ten have up to 34 lines.
constexpr int ShortFunction = 60;
constexpr int AroundMark = 8;
constexpr int ReadLimit = 400; // Lines in all.
constexpr size_t BriefMarks = 3;

bool digit(char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; }

// The innermost function, method, property or test that holds a line, its
// leading comments included; null when none does.
const DeclarationFact *functionAt(const Facts &facts, int line) {
    const DeclarationFact *best = nullptr;
    for (const auto &d : facts.declarations) {
        const auto kind = HitKind(d.kind);
        if (kind == HitKind::Field || kind == HitKind::Static || line < d.firstLine || line > d.endLine) continue;
        if (!best || d.endLine - d.firstLine < best->endLine - best->firstLine) best = &d;
    }
    return best;
}
const FragmentFact *fragmentAt(const Facts &facts, int line, bool enumOnly) {
    const FragmentFact *best = nullptr;
    for (const auto &f : facts.fragments) {
        if ((enumOnly && !f.isEnum) || line < f.firstLine || line > f.endLine) continue;
        if (!best || f.endLine - f.firstLine < best->endLine - best->firstLine) best = &f;
    }
    return best;
}
std::string named(const DeclarationFact &d, const Facts &facts) {
    return std::string(kindWord(HitKind(d.kind))) + " " + std::string(facts.text(d.name));
}
Hit whole(const DeclarationFact &d, size_t file, const Facts &facts) {
    Hit hit{HitKind(d.kind), file, d.line, 1, d.firstLine, std::max(d.endLine, d.line), true, std::string(facts.text(d.name))};
    return hit;
}
// Lines of a file, saying which functions they cut through.
Hit lines(size_t file, int from, int to, int count, const Facts &facts) {
    Hit hit{HitKind::Lines, file, from, 1, from, to, true, {}};
    hit.note = std::to_string(from) + "-" + std::to_string(to) + " of " + std::to_string(count);
    const auto *first = functionAt(facts, from), *last = functionAt(facts, to);
    if (first && first->firstLine == from) first = nullptr;
    if (last && last->endLine == to) last = nullptr;
    auto extent = [&](const DeclarationFact &d) {
        return named(d, facts) + " (" + std::to_string(d.firstLine) + "-" + std::to_string(d.endLine) + ")";
    };
    if (first && first == last) hit.note += ", inside " + extent(*first);
    else {
        if (first) hit.note += ", starts inside " + extent(*first);
        if (last) hit.note += ", ends inside " + extent(*last);
        if (!first && !last)
            if (const auto *f = fragmentAt(facts, from, false); f && f->firstLine < from)
                hit.note += std::string(", in ") + (f->isEnum ? "enum " : "container ") + std::string(facts.text(f->name));
    }
    return hit;
}
void check(const Place &place, int count) {
    if (place.line > count)
        throw std::runtime_error(place.path.generic_u8string() + " has only " + std::to_string(count) + " lines");
}
} // namespace

std::optional<Place> Place::parse(const std::string &word, const fs::path &workingFolder) {
    if (word.find_first_of("*?\"<>|(){}\n") != std::string::npos) return std::nullopt;
    // The last ".dk" that ends the word or comes before a colon.
    size_t end = word.rfind(".dk");
    while (end != std::string::npos && end + 3 < word.size() && word[end + 3] != ':') end = end ? word.rfind(".dk", end - 1) : std::string::npos;
    if (end == std::string::npos || end == 0) return std::nullopt;
    end += 3;

    Place place;
    place.written = word;
    auto name = word.substr(0, end);
#ifdef _WIN32
    // Git Bash leaves /c/Epic/A.dk:5 as it is, though it turns /c/Epic/A.dk into C:/Epic/A.dk.
    if (name.size() > 3 && name[0] == '/' && name[2] == '/' && std::isalpha(static_cast<unsigned char>(name[1])))
        name = std::string(1, name[1]) + ":" + name.substr(2);
#endif
    place.path = (workingFolder / fs::u8path(name)).lexically_normal();
    size_t at = end;
    auto number = [&](int &value) {
        const size_t start = at;
        while (at < word.size() && digit(word[at])) value = std::min(value * 10 + (word[at++] - '0'), LastLine / 100);
        return at > start;
    };
    if (at < word.size()) {
        ++at; // The colon.
        if (!number(place.line)) return at == word.size() ? std::optional<Place>(place) : std::nullopt;
        place.kind = Kind::Line;
        if (at < word.size() && (word[at] == '-' || word[at] == ',')) {
            place.kind = Kind::Range;
            ++at;
            if (at < word.size() && word[at] == '$') ++at, place.endLine = LastLine; // sed's last line.
            else if (!number(place.endLine)) place.endLine = LastLine;
        } else if (at < word.size() && word[at] == ':') {
            ++at;
            int column = 0;
            number(column);
            if (at < word.size() && word[at] == ':') ++at;
        }
        if (at != word.size()) return std::nullopt;
        place.line = std::max(place.line, 1);
        if (place.kind == Kind::Range && place.endLine < place.line)
            throw std::runtime_error(word + ": the last line comes before the first");
    }
    return place;
}
std::vector<Place> Place::parseAll(const std::vector<std::string> &words, const fs::path &workingFolder) {
    std::vector<Place> places;
    for (const auto &word : words) {
        auto place = parse(word, workingFolder);
        if (!place) return {};
        places.push_back(std::move(*place));
    }
    return places;
}

Selection selectionFor(const Place &place) {
    std::error_code error;
    if (!fs::is_regular_file(place.path, error)) throw std::runtime_error("no file " + place.path.generic_u8string());
    auto selection = Selection::find({}, place.path.parent_path());
    if (!selection.projects.empty()) return selection;
    LoadOptions alone;
    alone.project = place.path;
    return Selection::find(alone, place.path.parent_path());
}
size_t fileOf(const Place &place, const Index &index) {
    std::error_code error;
    const auto canonical = fs::canonical(place.path, error);
    if (error) throw std::runtime_error("no file " + place.path.generic_u8string());
    const auto path = canonical.u8string();
    size_t i = 0;
    while (i < index.files.size() && index.files[i].path != path) ++i;
    return i;
}

std::vector<Hit> show(const Place &place, size_t file, Index &index, int context) {
    index.need({file}, Index::Level::Declarations);
    const auto &facts = index.files[file].facts;
    std::vector<Hit> hits;
    if (place.kind == Place::Kind::File) {
        for (const auto &f : facts.fragments)
            hits.push_back({f.isEnum ? HitKind::Enum : HitKind::Container, file, f.line, 1, f.line, f.line, false, std::string(facts.text(f.name))});
        for (const auto &d : facts.declarations)
            hits.push_back({HitKind(d.kind), file, d.line, d.column, d.line, d.line, false, std::string(facts.text(d.name))});
        std::stable_sort(hits.begin(), hits.end(), [](const Hit &a, const Hit &b) { return std::tie(a.line, a.column) < std::tie(b.line, b.column); });
        return hits;
    }
    const int count = index.lineCount(file);
    check(place, count);
    if (place.kind == Place::Kind::Range) {
        hits.push_back(lines(file, place.line, std::min(place.endLine, count), count, facts));
        return hits;
    }
    if (!context) {
        if (const auto *d = functionAt(facts, place.line)) hits.push_back(whole(*d, file, facts));
        else if (const auto *f = fragmentAt(facts, place.line, true))
            hits.push_back({HitKind::Enum, file, f->line, 1, f->firstLine, f->endLine, true, std::string(facts.text(f->name))});
    }
    if (hits.empty()) {
        const int around = context ? context : Around;
        hits.push_back(lines(file, std::max(1, place.line - around), std::min(count, place.line + around), count, facts));
    }
    hits.back().marked.push_back(place.line);
    return hits;
}
Range rangeOf(const Place &place, size_t file, Index &index) {
    if (place.kind == Place::Kind::File) return {file, 1, LastLine};
    check(place, index.lineCount(file));
    if (place.kind == Place::Kind::Range) return {file, place.line, place.endLine};
    index.need({file}, Index::Level::Declarations);
    if (const auto *d = functionAt(index.files[file].facts, place.line)) return {file, d->firstLine, d->endLine};
    return {file, place.line, place.line};
}

size_t read(std::vector<Hit> &hits, Index &index, int context) {
    std::vector<size_t> files;
    for (const auto &h : hits)
        if (!h.code && (files.empty() || files.back() != h.file)) files.push_back(h.file);
    index.need(files, Index::Level::Declarations);
    std::vector<Hit> wide;
    for (auto &h : hits) {
        const auto &facts = index.files[h.file].facts;
        const auto *d = h.code ? nullptr : functionAt(facts, h.line);
        if (!d) {
            wide.push_back(std::move(h));
            continue;
        }
        // Hits come in line order, so the same function is among the last
        // ones; a nested one may lie between.
        auto same = std::find_if(wide.rbegin(), wide.rend(), [&](const Hit &w) { return w.file != h.file || (w.code && w.line == d->line && w.endLine == d->endLine); });
        if (same == wide.rend() || same->file != h.file) wide.push_back(whole(*d, h.file, facts)), same = wide.rbegin();
        if (same->marked.empty() || same->marked.back() != h.line) same->marked.push_back(h.line);
    }
    hits = std::move(wide);

    const int around = context ? context : AroundMark;
    int left = ReadLimit;
    size_t brief = 0;
    for (auto &h : hits) {
        if (h.marked.empty()) continue;
        const int size = h.endLine - h.firstLine + 1;
        int cost = size;
        if (size > ShortFunction) {
            auto add = [&](int from, int to) {
                from = std::max(from, h.firstLine), to = std::min(to, h.endLine);
                // A gap of a line or two takes no less room than the lines.
                if (!h.parts.empty() && from <= h.parts.back().endLine + 3) h.parts.back().endLine = std::max(h.parts.back().endLine, to);
                else h.parts.push_back({from, to});
            };
            add(h.line, h.line);
            for (const int line : h.marked) add(line - around, line + around);
            cost = 0;
            for (const auto &part : h.parts) cost += part.endLine - part.line + 1;
        }
        if (cost <= left) {
            left -= cost;
            continue;
        }
        ++brief;
        h.parts.clear();
        for (size_t k = 0; k < std::min(h.marked.size(), BriefMarks); ++k) h.parts.push_back({h.marked[k], h.marked[k]});
        if (h.marked.size() > BriefMarks) h.note = std::to_string(h.marked.size()) + " matching lines, " + std::to_string(BriefMarks) + " shown";
    }
    return brief;
}
} // namespace duckq
