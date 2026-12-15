#include "Places.h"
#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <tuple>

namespace duckq {
const DeclarationFact *functionAt(const Facts &facts, int line) {
    const DeclarationFact *best = nullptr;
    for (const auto &d : facts.declarations) {
        const auto kind = HitKind(d.kind);
        if (kind == HitKind::Field || kind == HitKind::Static || line < d.firstLine || line > d.endLine) continue;
        if (!best || d.endLine - d.firstLine < best->endLine - best->firstLine) best = &d;
    }
    return best;
}
Hit whole(const DeclarationFact &d, size_t file, const Facts &facts) {
    Hit hit{HitKind(d.kind), file, d.line, 1, d.firstLine, std::max(d.endLine, d.line), true, std::string(facts.text(d.name))};
    return hit;
}

namespace {
constexpr int Around = 10; // Lines shown on each side of a line outside every function.

bool digit(char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; }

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

Hit stretch(int line, size_t file, Index &index) {
    const auto &facts = index.files[file].facts;
    const auto *f = fragmentAt(facts, line, false);
    int from = f ? f->firstLine : 1, to = f ? f->endLine : index.lineCount(file);
    auto keepOut = [&](int first, int last) {
        if (last < line) from = std::max(from, last + 1);
        if (first > line) to = std::min(to, first - 1);
    };
    for (const auto &d : facts.declarations)
        if (const auto kind = HitKind(d.kind); kind != HitKind::Field && kind != HitKind::Static) keepOut(d.firstLine, d.endLine);
    // Containers inside this one, or beside it, have their own.
    for (const auto &other : facts.fragments) keepOut(other.firstLine, other.endLine);
    auto blank = [&](int at) { return index.lineText(file, at).find_first_not_of(" \t\r") == std::string::npos; };
    while (from < line && blank(from)) ++from;
    while (to > line && blank(to)) --to;
    return {HitKind::Lines, file, from, 1, from, to, true, f ? std::string(f->isEnum ? "in enum " : "in container ") + std::string(facts.text(f->name)) : "outside every container"};
}

std::optional<Place> Place::parse(const std::string &word, const fs::path &workingFolder) {
    if (word.find_first_of("*?\"<>|(){}\n") != std::string::npos) return std::nullopt;
    // The last ".dk" that ends the word or comes before a colon.
    size_t end = word.rfind(".dk");
    while (end != std::string::npos && end + 3 < word.size() && word[end + 3] != ':') end = end ? word.rfind(".dk", end - 1) : std::string::npos;
    if (end == std::string::npos || end == 0) return std::nullopt;
    end += 3;

    Place place;
    place.written = word;
    const auto name = word.substr(0, end);
    place.path = writtenPath(name, workingFolder);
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

std::vector<Place> located(const std::vector<Place> &places, const Index &index) {
    std::vector<Place> found;
    for (const auto &place : places) {
        std::error_code error;
        if (fs::is_regular_file(place.path, error)) {
            found.push_back(place);
            continue;
        }
        const auto name = place.written.substr(0, place.written.rfind(".dk") + 3);
        const auto files = filesNamed(name, index);
        if (files.empty()) throw std::runtime_error("no file " + name + " here or in this project");
        if (files.size() > 1 && place.kind != Place::Kind::File) {
            std::string all;
            for (const auto file : files) all += "\n  " + index.files[file].display + place.written.substr(name.size());
            throw std::runtime_error(place.written + " can be in " + std::to_string(files.size()) + " files:" + all);
        }
        for (const auto file : files) {
            found.push_back(place);
            found.back().path = fs::u8path(index.files[file].path);
        }
    }
    return found;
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
    hits.back().marked.push_back({place.line, 1});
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

} // namespace duckq
