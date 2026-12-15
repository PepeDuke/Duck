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
// Headings alone get at most this much, so that some code shows among hundreds.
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

// One-line hits become marks of the function they are in. Two queries may
// also find the function itself, or a line of the comments above it.
std::vector<Hit> gather(std::vector<Hit> &hits, Index &index) {
    std::vector<size_t> files;
    for (const auto &h : hits)
        if (files.empty() || files.back() != h.file) files.push_back(h.file);
    index.need(files, Index::Level::Declarations);
    std::vector<Hit> gathered;
    size_t last = SIZE_MAX; // The last stretch between functions.
    std::map<std::tuple<size_t, int, int>, size_t> known; // Code by file, line and last line.
    for (auto &h : hits) {
        Hit code = h;
        if (!h.code) {
            const auto &facts = index.files[h.file].facts;
            const auto *d = functionAt(facts, h.line);
            // Hits come in line order, so the same stretch is the last one or not there yet.
            if (!d && last < gathered.size() && gathered[last].file == h.file && h.line <= gathered[last].endLine) code = gathered[last];
            else code = d ? whole(*d, h.file, facts) : stretch(h.line, h.file, index);
        }
        const auto [at, added] = known.emplace(std::make_tuple(code.file, code.line, code.endLine), gathered.size());
        if (added && code.kind == HitKind::Lines) last = gathered.size();
        if (added) gathered.push_back(std::move(code));
        if (h.code) continue;
        auto &marked = gathered[at->second].marked;
        if (marked.empty() || marked.back().line != h.line) marked.push_back({h.line, h.column});
    }
    for (auto &h : gathered)
        std::sort(h.marked.begin(), h.marked.end(), [](const Hit::Mark &a, const Hit::Mark &b) { return a.line < b.line; });
    return gathered;
}
} // namespace

ReadSummary read(std::vector<Hit> &hits, Index &index, const ReadOptions &options) {
    ReadSummary summary;
    summary.matches = hits.size();
    const auto all = gather(hits, index);
    const Reader reader{index, options};
    std::vector<Level> levels(all.size(), options.full ? Level::Whole : Level::Dropped);
    if (!options.full) {
        OutputOptions printed;
        printed.cutCode = true;
        std::vector<size_t> sizes(all.size());
        size_t used = 0;
        for (const auto level : {Level::Heading, Level::Matches, Level::Near, Level::Far, Level::Whole}) {
            if (options.context && level > Level::Near) break;
            const size_t room = level == Level::Heading ? HeadingRoom : Room;
            for (size_t i = 0; i < all.size(); ++i) {
                if (level > Level::Heading && levels[i] == Level::Dropped) continue;
                // Too long at this size of function to be worth printing out to measure.
                if (level == Level::Whole && all[i].code && size_t(all[i].endLine - all[i].firstLine) * 8 > room) continue;
                const auto size = printedSize(reader.at(all[i], level), index, printed, room - std::min(room, used - sizes[i]));
                if (used - sizes[i] + size > room) continue;
                used = used - sizes[i] + size;
                sizes[i] = size;
                levels[i] = level;
            }
        }
    }
    hits.clear();
    for (size_t i = 0; i < all.size(); ++i) {
        const bool function = all[i].kind != HitKind::Lines && !reader.container(all[i]);
        ++(function ? summary.functions : summary.others);
        if (levels[i] == Level::Dropped) {
            ++summary.dropped;
            continue;
        }
        hits.push_back(reader.at(all[i], levels[i]));
        if (hits.back().partial) ++(hits.back().parts.empty() ? summary.named : summary.partly);
    }
    return summary;
}
} // namespace duckq
