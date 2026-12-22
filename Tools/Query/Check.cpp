#include "Check.h"
#include <algorithm>
#include <set>

namespace duckq {
namespace {
// Paths under the folder the command runs in, shortened as everywhere else.
std::string shortened(std::string text, const Index &index) {
    for (const auto &file : index.files) {
        const size_t cut = file.path.size() - std::min(file.path.size(), file.display.size());
        if (!cut) continue; // Not below it.
        const auto prefix = file.path.substr(0, cut);
        for (size_t at = 0; (at = text.find(prefix, at)) != std::string::npos;) {
            text.erase(at, cut);
            for (; at < text.size() && text[at] != ':' && text[at] != '\n'; ++at)
                if (text[at] == '\\') text[at] = '/';
        }
        break;
    }
    return text;
}
std::string count(size_t n, const char *what) { return std::to_string(n) + " " + what + (n == 1 ? "" : "s"); }
} // namespace

duck::Target targetOf(const std::string &name) {
    if (name == "native") return duck::HostTarget;
    if (name == "windows") return duck::Target::Windows;
    if (name == "linux") return duck::Target::Linux;
    if (name == "wasm64") return duck::Target::Wasm64;
    throw std::runtime_error("--target is native, windows, linux or wasm64, not " + name);
}

int check(Model &model, Index &index, std::optional<duck::Target> target, const SearchOptions &search, const OutputOptions &output,
          std::ostream &out, std::ostream &error) {
    const auto &plan = index.project();
    const auto builds = model.chosen(target);
    std::set<std::string> covered;
    for (const auto i : builds) covered.insert(plan.projects[plan.builds[i].project].path);
    // Projects that some other system can have, but not the one checked.
    std::vector<const UnreadProject *> skipped;
    bool whole = true;
    for (const auto &project : plan.unread) {
        whole = whole && !project.whole;
        if (!project.whole && !covered.count(project.path) && project.target == target.value_or(duck::HostTarget)) skipped.push_back(&project);
    }
    if (builds.empty())
        throw std::runtime_error(plan.projects.empty() ? "check needs a .dkp project or one .dk file (-p <path>): without a project nothing says which files belong together"
                                                       : "no project here is built for that system");
    model.check(builds);

    // The same error in several builds is one error.
    struct Found {
        const Problem *problem;
        size_t file; // In the index, or SIZE_MAX.
        std::vector<std::uint32_t> builds;
    };
    std::vector<Found> found;
    std::map<std::string, size_t> places;
    std::set<std::string> unsure;
    std::map<std::string, size_t> files;
    for (size_t i = 0; i < index.files.size(); ++i) files.emplace(index.files[i].path, i);
    for (const auto i : builds) {
        const auto &result = model.of(i);
        if (result.unsure) unsure.insert(plan.builds[i].module);
        for (const auto &problem : result.problems) {
            const auto [at, added] = places.emplace(problem.text, found.size());
            if (added) found.push_back({&problem, problem.path.empty() || !files.count(problem.path) ? SIZE_MAX : files.at(problem.path), {}});
            found[at->second].builds.push_back(i);
        }
    }
    auto inside = [](const std::vector<Range> &ranges, const Found &f) {
        return std::any_of(ranges.begin(), ranges.end(), [&](const Range &r) { return r.file == f.file && r.line <= f.problem->line && f.problem->line <= r.endLine; });
    };
    const auto all = found.size();
    found.erase(std::remove_if(found.begin(), found.end(), [&](const Found &f) {
        return (search.scope && !inside(*search.scope, f)) || (search.excluded && inside(*search.excluded, f));
    }), found.end());
    std::stable_sort(found.begin(), found.end(), [&](const Found &a, const Found &b) {
        auto place = [&](const Found &f) {
            return std::make_tuple(f.file == SIZE_MAX ? std::string() : index.files[f.file].display, f.problem->line, f.problem->column);
        };
        return place(a) < place(b);
    });

    // The builds that have the file but not the error, or all when it has no file.
    auto others = [&](const Found &f) {
        for (const auto i : builds) {
            if (std::find(f.builds.begin(), f.builds.end(), i) != f.builds.end()) continue;
            const auto &sources = plan.sourceSets[plan.builds[i].sources];
            if (f.file == SIZE_MAX || std::find(sources.begin(), sources.end(), std::uint32_t(f.file)) != sources.end()) return true;
        }
        return false;
    };
    if (output.count) out << found.size() << '\n';
    else if (output.json) {
        out << '[';
        for (size_t i = 0; i < found.size(); ++i) {
            const auto &p = *found[i].problem;
            out << (i ? ",\n " : "\n ") << "{\"file\": " << (found[i].file == SIZE_MAX ? "null" : jsonString(index.files[found[i].file].display)) << ", \"line\": " << p.line
                << ", \"column\": " << p.column << ", \"message\": " << jsonString(p.message) << ", \"text\": " << jsonString(shortened(p.text, index)) << ", \"builds\": [";
            for (size_t k = 0; k < found[i].builds.size(); ++k) out << (k ? ", " : "") << jsonString(model.describe(found[i].builds[k]));
            out << "]}";
        }
        out << (found.empty() ? "]\n" : "\n]\n");
    } else
        for (const auto &f : found) {
            out << shortened(f.problem->text, index);
            if (!others(f)) continue;
            out << "  only in";
            for (size_t k = 0; k < f.builds.size(); ++k) out << (k ? ", " : " ") << model.describe(f.builds[k]);
            out << '\n';
        }

    std::set<std::uint32_t> projects;
    for (const auto i : builds) projects.insert(plan.builds[i].project);
    error << "duckq: " << (found.empty() ? whole && skipped.empty() ? "no errors" : "no errors in the projects that were checked" : count(found.size(), "error"));
    if (all != found.size()) error << " here, " << all - found.size() << " elsewhere";
    error << "; checked " << count(builds.size(), "module build") << " of " << count(projects.size(), "project") << " with debug flags:";
    size_t shown = 0;
    for (const auto i : projects) {
        const auto &project = plan.projects[i];
        error << (shown++ ? ", " : " ") << fs::u8path(project.path).filename().u8string();
        if (project.target != duck::HostTarget) error << (project.target == duck::Target::Wasm64 ? " (wasm64)" : project.target == duck::Target::Linux ? " (linux)" : " (windows)");
    }
    error << '\n';
    if (!skipped.empty()) {
        error << (target ? "duckq: note: not checked, as they are not made for that system:" : "duckq: not checked, as it cannot be read for this system:");
        for (const auto *project : skipped) {
            error << (project == skipped.front() ? " " : ", ") << fs::u8path(project->path).filename().u8string();
            if (!target) error << ": " << project->message;
        }
        error << '\n';
    }
    if (!unsure.empty()) {
        error << "duckq: note: only the syntax was checked of modules that use one with errors in its declarations:";
        for (const auto &module : unsure) error << ' ' << module;
        error << '\n';
    }
    // Asked for by name, a system that a project does not have is no error.
    return !skipped.empty() && !target ? 2 : found.empty() ? 0 : 1;
}
} // namespace duckq
