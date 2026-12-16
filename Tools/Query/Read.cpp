#include "Read.h"
#include "Output.h"
#include "Places.h"
#include <algorithm>
#include <map>
#include <tuple>

namespace duckq {
namespace {
// Characters in all. Claude's Bash tool cuts an answer off at 30,000.
constexpr size_t Room = 24000;
// Headings alone get at most half of what is free, so that some code shows among hundreds.
constexpr size_t HeadingRoom = Room / 2;
constexpr size_t FirstMarks = 3;
// Lines above and below a match. Past sessions read further down than up.
struct Distance { int above, below; };
constexpr Distance Near{12, 20}, Far{20, 40};

enum class Level : std::uint8_t { Dropped, Heading, Matches, Near, Far, Whole };

struct Reader {
    Index &index;
    const ReadOptions &options;

    bool container(const Hit &h) const { return h.kind == HitKind::Container || h.kind == HitKind::Enum || h.kind == HitKind::Block; }

    // The same hit, showing only what a level does.
    Hit at(const Hit &h, Level level) const {
        Hit shown = h;
        if (!h.code || level == Level::Whole) return shown;
        shown.parts.clear();
        shown.partial = true;
        auto add = [&](int from, int to, int join) {
            from = std::max(from, h.firstLine), to = std::min(to, h.endLine);
            if (from > to) return;
            if (!shown.parts.empty() && from <= shown.parts.back().endLine + join) shown.parts.back().endLine = std::max(shown.parts.back().endLine, to);
            else shown.parts.push_back({from, to});
        };
        // A container without matches of its own shows its members, one line each.
        if (container(h) && h.marked.empty()) {
            if (level == Level::Heading) return shown;
            const auto &facts = index.files[h.file].facts;
            add(h.line, h.line, 1);
            std::vector<int> members;
            for (const auto &d : facts.declarations)
                if (d.line > h.line && d.line <= h.endLine) members.push_back(d.line);
            std::sort(members.begin(), members.end());
            for (const int line : members) add(line, line, 1);
            shown.outline = true;
            return shown;
        }
        std::vector<int> lines;
        for (const auto &mark : h.marked) lines.push_back(mark.line);
        if (lines.empty()) lines.push_back(h.line);
        if (level == Level::Heading || level == Level::Matches) {
            const size_t count = level == Level::Heading ? 0 : std::min(lines.size(), FirstMarks);
            for (size_t k = 0; k < count; ++k) add(lines[k], lines[k], 1);
            if (h.marked.size() > count) {
                shown.note = std::to_string(h.marked.size()) + (h.marked.size() == 1 ? " match" : " matching lines");
                if (count) shown.note += ", " + std::to_string(count) + " shown";
            }
            return shown;
        }
        const auto distance = options.context ? Distance{options.context, options.context} : level == Level::Near ? Near : Far;
        if (h.kind != HitKind::Lines) add(h.line, h.line, 1);
        // A gap of a line or two takes no less room than the lines.
        for (const int line : lines) add(line - distance.above, line + distance.below, 3);
        // Nor does a missing last line or two.
        if (h.endLine - shown.parts.back().endLine <= 3) shown.parts.back().endLine = h.endLine;
        if (shown.parts.front().line - h.firstLine <= 3) shown.parts.front().line = h.firstLine;
        if (shown.parts.size() == 1 && shown.parts[0].line == h.firstLine && shown.parts[0].endLine == h.endLine) shown.parts.clear(), shown.partial = false;
        return shown;
    }
};

// A function or a stretch, and why it is here.
struct Item {
    Hit hit;
    bool found = false;     // The search found it, or something in it.
    bool always = false;    // Lines asked for by number.
    size_t asked = SIZE_MAX; // Its place in `asked`, for a part of a file.
    Level level = Level::Dropped;
    size_t size = 0;
};

// One-line hits become marks of the function they are in, or of the lines
// asked for. Two queries may also find the function itself, or a line of the
// comments above it.
std::vector<Item> gather(std::vector<Hit> &hits, const std::vector<ReadPlace> &asked, Index &index) {
    std::vector<size_t> files;
    for (const auto &place : asked) files.push_back(place.file);
    for (const auto &h : hits)
        if (files.empty() || files.back() != h.file) files.push_back(h.file);
    std::sort(files.begin(), files.end());
    files.erase(std::unique(files.begin(), files.end()), files.end());
    index.need(files, Index::Level::Declarations);

    std::vector<Item> items;
    std::map<std::tuple<size_t, int, int>, size_t> known; // Code by file, line and last line.
    auto add = [&](Hit code) {
        const auto [at, added] = known.emplace(std::make_tuple(code.file, code.line, code.endLine), items.size());
        if (added) items.push_back({std::move(code)});
        return at->second;
    };
    auto around = [&](int line, size_t file) {
        const auto &facts = index.files[file].facts;
        const auto *d = functionAt(facts, line);
        return d ? whole(*d, file, facts) : stretch(line, file, index);
    };
    for (size_t k = 0; k < asked.size(); ++k) {
        for (const auto &lines : asked[k].lines) items[add(lines)].always = true;
        if (!asked[k].lines.empty()) continue;
        const int count = index.lineCount(asked[k].file);
        for (int line = 1; line <= count; ++line) {
            if (index.lineText(asked[k].file, line).find_first_not_of(" \t") == std::string::npos) continue;
            auto part = around(line, asked[k].file);
            part.asked = true;
            line = std::max(line, part.endLine);
            auto &item = items[add(std::move(part))];
            if (item.asked == SIZE_MAX && !item.always) item.asked = k;
        }
    }
    const size_t places = items.size();

    size_t last = SIZE_MAX; // The last stretch between functions.
    for (auto &h : hits) {
        size_t at = places;
        if (h.code) at = add(h);
        else {
            for (size_t i = 0; i < places && at == places; ++i)
                if (items[i].always && items[i].hit.file == h.file && items[i].hit.firstLine <= h.line && h.line <= items[i].hit.endLine) at = i;
            // Hits come in line order, so the same stretch is the last one or not there yet.
            if (at < places) {}
            else if (last < items.size() && items[last].hit.file == h.file && h.line <= items[last].hit.endLine && !functionAt(index.files[h.file].facts, h.line)) at = last;
            else at = add(around(h.line, h.file));
            if (items[at].hit.kind == HitKind::Lines && !items[at].always) last = at;
            auto &marked = items[at].hit.marked;
            if (marked.empty() || marked.back().line != h.line) marked.push_back({h.line, h.column});
        }
        items[at].found = true;
    }
    for (auto &item : items) {
        auto &marked = item.hit.marked;
        std::sort(marked.begin(), marked.end(), [](const Hit::Mark &a, const Hit::Mark &b) { return a.line < b.line; });
        marked.erase(std::unique(marked.begin(), marked.end(), [](const Hit::Mark &a, const Hit::Mark &b) { return a.line == b.line; }), marked.end());
    }
    return items;
}
} // namespace

ReadSummary read(std::vector<Hit> &hits, const std::vector<ReadPlace> &asked, Index &index, const ReadOptions &options) {
    ReadSummary summary;
    summary.matches = hits.size();
    auto items = gather(hits, asked, index);
    const Reader reader{index, options};
    OutputOptions printed;
    printed.cutCode = true;
    size_t used = 0;
    auto raise = [&](Item &item, Level level, size_t room) {
        if (item.level >= level) return;
        if (level > Level::Heading && item.level == Level::Dropped) return;
        // Too long at this size of function to be worth printing out to measure.
        if (level == Level::Whole && item.hit.code && size_t(item.hit.endLine - item.hit.firstLine) * 8 > room) return;
        const auto size = printedSize(reader.at(item.hit, level), index, printed, room - std::min(room, used - item.size));
        if (used - item.size + size > room) return;
        used = used - item.size + size;
        item.size = size;
        item.level = level;
    };

    // Each file in one piece from its first line, as far as whole parts of it fit.
    std::vector<Hit> pieces(asked.size());
    std::vector<int> readTo(asked.size(), 0);
    auto readFile = [&](size_t k, size_t room) {
        const auto file = asked[k].file;
        const int count = index.lineCount(file);
        if (!asked[k].lines.empty() || !count) return;
        const size_t perLine = std::to_string(count).size() + 6;
        size_t size = index.files[file].display.size() + 80, best = 0; // Its heading.
        int line = 1;
        for (const auto &item : items) {
            if (item.asked != k) continue;
            used -= item.size; // It is in the piece now, or given back below.
            for (; line <= item.hit.endLine; ++line) size += index.lineText(file, line).size() + perLine;
            if (room != SIZE_MAX && used + size > room) {
                used += item.size;
                break;
            }
            best = size;
            readTo[k] = item.hit.endLine;
        }
        while (readTo[k] && readTo[k] < count && index.lineText(file, readTo[k] + 1).find_first_not_of(" \t") == std::string::npos) ++readTo[k];
        if (!readTo[k]) return;
        used += best;
        Place lines;
        lines.kind = Place::Kind::Range, lines.line = 1, lines.endLine = readTo[k];
        pieces[k] = show(lines, file, index, 0).front();
        pieces[k].asked = true;
        for (auto &item : items) {
            if (item.asked != k || item.hit.endLine > readTo[k]) continue;
            item.size = 0, item.level = Level::Whole;
            pieces[k].marked.insert(pieces[k].marked.end(), item.hit.marked.begin(), item.hit.marked.end());
        }
        std::sort(pieces[k].marked.begin(), pieces[k].marked.end(), [](const Hit::Mark &a, const Hit::Mark &b) { return a.line < b.line; });
    };

    for (auto &item : items)
        if (item.always || options.full) {
            item.level = Level::Whole;
            if (!options.full) used += item.size = printedSize(item.hit, index, printed, SIZE_MAX);
        }
    if (options.full) {
        for (size_t k = 0; k < asked.size(); ++k) readFile(k, SIZE_MAX);
    } else {
        // Lines asked for always show; the rest shares what they leave.
        summary.crowded = used > HeadingRoom;
        const auto headings = used + (Room - std::min(used, Room)) / 2;
        for (auto &item : items)
            if (item.found) raise(item, Level::Heading, headings);
        for (auto &item : items)
            if (item.found) raise(item, Level::Matches, Room);
        for (size_t k = 0; k < asked.size(); ++k) readFile(k, Room);
        for (const auto level : {Level::Near, Level::Far, Level::Whole}) {
            if (options.context && level > Level::Near) break;
            for (auto &item : items)
                if (item.found) raise(item, level, Room);
        }
    }

    for (size_t k = 0; k < asked.size(); ++k)
        if (const int count = index.lineCount(asked[k].file); asked[k].lines.empty() && readTo[k] < count) summary.cut.push_back({asked[k].file, readTo[k], count, {}});

    hits.clear();
    for (auto &item : items) {
        const bool function = item.hit.kind != HitKind::Lines && !reader.container(item.hit);
        if (item.found) ++(function ? summary.functions : summary.others);
        if (item.asked != SIZE_MAX && item.hit.endLine <= readTo[item.asked]) {
            if (auto &piece = pieces[item.asked]; piece.code) hits.push_back(std::move(piece)), piece.code = false;
        } else {
            if (item.asked != SIZE_MAX && function && item.level != Level::Whole)
                for (auto &cut : summary.cut)
                    if (cut.file == item.hit.file) cut.functions.push_back(item.hit);
            if (item.found && item.level == Level::Dropped) ++summary.dropped;
            if (item.level != Level::Dropped) {
                hits.push_back(reader.at(item.hit, item.level));
                if (hits.back().partial) ++(hits.back().parts.empty() ? summary.named : summary.partly);
            }
        }
        if (item.found) summary.places.push_back(std::move(item.hit));
    }
    return summary;
}
} // namespace duckq
