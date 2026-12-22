#include "Plan.h"
#include "Store.h"
#include "../../BuildTool/Project.h"
#include <algorithm>
#include <sstream>
#include <atomic>
#include "Workers.h"

namespace duckq {
namespace {
// The project files of the nearest folder, from `start` upward, that has any.
// A folder can hold several variants (Game.dkp, Game.Web.dkp, Game.Server.dkp):
// all of them are searched together, so no platform's files are missed.
std::vector<fs::path> findProjects(const fs::path &start) {
    for (auto folder = start;; folder = folder.parent_path()) {
        std::vector<fs::path> found;
        std::error_code error;
        for (const auto &item : fs::directory_iterator(folder, error))
            if (item.path().extension() == ".dkp" && item.is_regular_file(error)) found.push_back(item.path());
        if (!found.empty()) {
            std::sort(found.begin(), found.end());
            return found;
        }
        if (folder == folder.parent_path()) return {};
    }
}
// Whether a project, or one it references, says anything about its web page.
bool forWeb(const duckbuild::WebSettings &web) {
    return web.memory || web.maxMemory || web.stack || web.memoryGrowth || web.jspi || !web.runtimeMethods.empty();
}
duck::Target targetNamed(const std::string &name) {
    return name == "linux" ? duck::Target::Linux : name == "wasm64" ? duck::Target::Wasm64 : duck::HostTarget;
}
// What a plan takes from something it watches: of a folder a hash of the names
// in it and what each is, in any order, and of a source only that it is there.
// 0 for project files and the like, whose contents matter.
std::uint64_t namesIn(const fs::path &folder) {
    std::error_code error;
    if (folder.extension() == ".dk" && fs::is_regular_file(folder, error)) return 1;
    std::uint64_t names = 0;
    for (fs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
        std::error_code unknown;
        names += hashText(it->path().filename().u8string() + char('0' + int(it->symlink_status(unknown).type()))) | 1;
    }
    return error ? 0 : names;
}
std::string located(const toml::parse_error &error) {
    const auto &source = error.source();
    const auto file = source.path ? fs::u8path(*source.path).filename().u8string() + ":" : std::string("line ");
    return file + std::to_string(source.begin.line) + ":" + std::to_string(source.begin.column) + ": " + std::string(error.description());
}
std::string describe(const UnreadProject &project) {
    const auto name = fs::u8path(project.path).filename().u8string() + ":";
    return project.message.compare(0, name.size(), name) == 0 ? project.message : name + " " + project.message;
}
} // namespace

Selection Selection::find(const LoadOptions &options, const fs::path &workingFolder) {
    Selection selection;
    if (options.project.empty()) {
        selection.projects = findProjects(workingFolder);
        selection.origin = selection.projects.empty() ? workingFolder : selection.projects.front().parent_path();
        selection.folder = selection.origin;
        return selection;
    }
    const auto project = workingFolder / options.project;
    if (!fs::exists(project)) throw std::runtime_error("not found: " + options.project.u8string());
    selection.origin = fs::canonical(project);
    if (selection.origin.extension() == ".dkp") {
        selection.projects.push_back(selection.origin);
        selection.origin = selection.origin.parent_path();
    }
    if (fs::is_directory(selection.origin)) selection.folder = selection.origin;
    return selection;
}
void Selection::needProject(const LoadOptions &options, const fs::path &workingFolder) const {
    if (!options.project.empty() || !projects.empty()) return;
    std::string message = "there is no Duck project (.dkp file) in " + workingFolder.u8string() + " or in a folder above it";
    std::vector<std::string> below;
    std::error_code error;
    for (fs::directory_iterator it(workingFolder, error), end; !error && it != end; it.increment(error)) {
        const auto name = it->path().filename().u8string();
        std::error_code unknown;
        if (name.empty() || name[0] == '.' || !it->is_directory(unknown)) continue;
        for (fs::directory_iterator inner(it->path(), unknown); !unknown && inner != end; inner.increment(unknown))
            if (inner->path().extension() == ".dkp") {
                below.push_back(name);
                break;
            }
    }
    if (!below.empty()) {
        std::sort(below.begin(), below.end());
        message += "\nduckq: note: these folders in it have one, run duckq there:";
        for (size_t i = 0; i < std::min<size_t>(below.size(), 8); ++i) message += (i ? ", " : " ") + below[i];
        if (below.size() > 8) message += " and " + std::to_string(below.size() - 8) + " more";
    }
    throw std::runtime_error(message);
}
std::string Selection::identity() const {
    auto text = origin.u8string();
    for (const auto &project : projects) text += "\n" + project.u8string();
    return text;
}
fs::path Selection::indexFile() const {
    static const char digits[] = "0123456789abcdef";
    std::string name;
    for (auto h = hashText(identity()); name.size() < 16; h >>= 4) name += digits[h & 15];
    return folder / ".duck" / "index" / (name + ".dkqi");
}

Plan Plan::read(const Selection &selection) {
    Plan plan;
    std::map<fs::path, Watch> touched;
    // Before the folder is read: what changes after this is noticed next time.
    auto watch = [&](const fs::path &path) {
        if (touched.count(path)) return;
        Watch watched{path.u8string(), fileKey(path.u8string())};
        watched.names = namesIn(path);
        touched.emplace(path, std::move(watched));
    };
    std::map<fs::path, size_t> seen;
    std::map<size_t, std::map<std::string, std::string>> flags; // Of files in projects with other flags: name to line, empty when they disagree.
    auto settle = [&](size_t file, const std::string &defines) {
        auto &known = flags[file];
        for (const std::string &lines : {plan.files[file].defines, defines}) {
            std::istringstream in(lines);
            for (std::string line; std::getline(in, line);)
                if (const auto [at, added] = known.emplace(line.substr(0, line.find('=')), line); !added && at->second != line) at->second.clear();
        }
        plan.files[file].defines.clear();
        for (const auto &[name, line] : known)
            if (!line.empty()) plan.files[file].defines += line + "\n";
    };
    auto add = [&](const fs::path &path, const std::string &module, bool own, const std::string &defines) {
        const auto [at, added] = seen.emplace(path, plan.files.size());
        if (added) plan.files.push_back({path.u8string(), FileRole::Source, module, own ? module : std::string(), defines});
        else {
            auto &file = plan.files[at->second];
            if (own && file.ownModule.empty()) file.ownModule = module;
            if (file.defines != defines) settle(at->second, defines);
        }
    };
    std::map<std::vector<std::uint32_t>, std::uint32_t> sets;
    auto sourceSet = [&](std::vector<std::uint32_t> files) {
        const auto [at, added] = sets.emplace(std::move(files), std::uint32_t(plan.sourceSets.size()));
        if (added) plan.sourceSets.push_back(at->first);
        return at->second;
    };
    auto remember = [](std::vector<std::string> &names, const std::string &name) {
        if (std::find(names.begin(), names.end(), name) == names.end()) names.push_back(name);
    };

    bool loose = false; // A file without a project, which is a program of its own.
    if (!selection.projects.empty()) {
        // Every project, for every system its {system} patterns can name, so
        // Windows-, Linux- and Web-only files are all found. A file belongs to
        // the first module that lists it.
        duckbuild::ReadLog log;
        log.touched = watch;
        duckbuild::readLog = &log;
        for (const auto &path : selection.projects) {
            const auto before = plan.projects.size(), unreadBefore = plan.unread.size();
            bool systems = false; // Whether any pattern depends on the system.
            for (const char *target : {"native", "linux", "wasm64"}) {
                if (target != std::string("native") && (!systems || targetNamed(target) == duck::HostTarget)) continue;
                try {
                    duckbuild::ProjectOptions options;
                    options.project = path;
                    options.target = target;
                    const duckbuild::ProjectFile project(options);
                    for (const auto &[id, module] : project.modules)
                        for (const auto &pattern : module.patterns) systems = systems || pattern.find("{system}") != std::string::npos;
                    const auto first = plan.builds.size();
                    const auto projectIndex = std::uint32_t(plan.projects.size());
                    std::map<std::string, std::uint32_t> placed; // This project's builds, by module.
                    for (const auto &[id, paths] : project.plan("")) {
                        const bool own = project.ownModules.count(id) != 0;
                        remember(plan.modules, id);
                        if (own) remember(plan.ownModules, id);
                        std::string defines;
                        for (const auto &define : project.modules.at(id).defines) defines += define + "\n";
                        PlannedBuild build;
                        build.project = projectIndex;
                        build.module = id;
                        build.defines = defines;
                        build.entry = id == project.entry;
                        std::vector<std::uint32_t> places;
                        for (const auto &file : paths) {
                            add(file, id, own, defines);
                            places.push_back(std::uint32_t(seen.at(file)));
                        }
                        build.sources = sourceSet(std::move(places));
                        for (const auto &dependency : project.modules.at(id).depends) build.depends.push_back(placed.at(dependency));
                        placed.emplace(id, std::uint32_t(plan.builds.size()));
                        plan.builds.push_back(std::move(build));
                    }
                    plan.projects.push_back({path.u8string(), targetNamed(target), forWeb(project.web)});
                    // Without {system} in a pattern, every system has the same files.
                    if (!systems)
                        for (const char *other : {"linux", "wasm64"}) {
                            if (targetNamed(other) == duck::HostTarget) continue;
                            const auto last = first + placed.size();
                            const auto moved = std::uint32_t(plan.builds.size() - first);
                            for (size_t i = first; i < last; ++i) {
                                auto build = plan.builds[i];
                                build.project = std::uint32_t(plan.projects.size());
                                for (auto &dependency : build.depends) dependency += moved;
                                plan.builds.push_back(std::move(build));
                            }
                            plan.projects.push_back({path.u8string(), targetNamed(other), forWeb(project.web)});
                        }
                    remember(plan.buildFolders, project.buildDir.u8string());
                } catch (const toml::parse_error &error) {
                    plan.unread.push_back({path.u8string(), targetNamed(target), false, located(error)});
                } catch (const std::exception &error) {
                    plan.unread.push_back({path.u8string(), targetNamed(target), false, error.what()});
                }
            }
            if (plan.projects.size() == before && plan.unread.size() > unreadBefore) {
                plan.unread.resize(unreadBefore + 1); // The first reason is enough.
                plan.unread.back().whole = true;
            }
        }
        duckbuild::readLog = nullptr;
        if (plan.projects.empty()) {
            std::string all;
            for (const auto &project : plan.unread) all += (all.empty() ? "" : "\nduckq: ") + describe(project);
            throw std::runtime_error(all);
        }
    } else if (selection.folder.empty()) {
        add(selection.origin, "", true, "");
        loose = true;
    } else {
        std::vector<fs::path> paths;
        watch(selection.origin);
        for (auto it = fs::recursive_directory_iterator(selection.origin, fs::directory_options::skip_permission_denied);
             it != fs::recursive_directory_iterator(); ++it) {
            const auto name = it->path().filename().u8string();
            if (it->is_directory()) {
                if (name.empty() || name[0] == '.' || name == "build") it.disable_recursion_pending();
                else watch(it->path());
            } else if (it->path().extension() == ".dk" && it->is_regular_file()) paths.push_back(fs::canonical(it->path()));
        }
        std::sort(paths.begin(), paths.end());
        for (const auto &path : paths) add(path, "", true, "");
    }

    if (loose) {
        plan.projects.push_back({selection.origin.u8string()});
        PlannedBuild build;
        build.sources = sourceSet({0});
        plan.builds.push_back(std::move(build));
    }

    // The standard library (Net, Http, Json, DB, Crypto) reaches duckc as
    // built-in interfaces; its container names come from its sources here.
#ifdef DUCK_SOURCE_DIR
    std::error_code missing;
    const auto standard = fs::u8path(DUCK_SOURCE_DIR) / "Standard";
    watch(standard);
    for (const auto &library : fs::directory_iterator(standard, missing)) {
        if (!library.is_directory()) continue;
        watch(library.path());
        for (const auto &item : fs::directory_iterator(library.path(), missing))
            if (item.path().extension() == ".dk" && !seen.count(item.path()))
                plan.files.push_back({item.path().u8string(), FileRole::Standard, {}, {}, {}});
    }
#endif
    for (auto &[path, watched] : touched) plan.watches.push_back(std::move(watched));
    return plan;
}

bool Plan::current() {
    std::atomic<bool> same{true};
    duck::parallelFor(watches.size(), [&](size_t i) {
        if (!same) return;
        auto &watched = watches[i];
        const auto key = fileKey(watched.path);
        if (key == watched.key) return;
        if (watched.names && namesIn(fs::u8path(watched.path)) == watched.names) watched.key = key;
        else same = false;
    });
    return same;
}

std::string Plan::save(const std::string &identity) const {
    ByteWriter out;
    out.text(identity);
    auto texts = [&](const std::vector<std::string> &values) {
        out.number(values.size());
        for (const auto &value : values) out.text(value);
    };
    texts(modules), texts(ownModules), texts(buildFolders);
    out.number(watches.size());
    for (const auto &w : watches) out.text(w.path), out.number(w.key.size), out.number(std::uint64_t(w.key.time)), out.number(w.names);
    out.number(unread.size());
    for (const auto &u : unread) out.text(u.path), out.number(std::uint64_t(u.target)), out.number(u.whole), out.text(u.message);
    out.number(files.size());
    for (const auto &f : files) out.text(f.path), out.number(std::uint64_t(f.role)), out.text(f.module), out.text(f.ownModule), out.text(f.defines);
    auto numbers = [&](const std::vector<std::uint32_t> &values) {
        out.number(values.size());
        for (const auto value : values) out.number(value);
    };
    out.number(projects.size());
    for (const auto &p : projects) out.text(p.path), out.number(std::uint64_t(p.target)), out.number(p.web);
    out.number(sourceSets.size());
    for (const auto &set : sourceSets) numbers(set);
    out.number(builds.size());
    for (const auto &b : builds)
        out.number(b.project), out.text(b.module), out.text(b.defines), out.number(b.sources), numbers(b.depends), out.number(b.entry);
    return std::move(out.bytes);
}
bool Plan::load(const std::string &bytes, const std::string &identity, Plan &plan) {
    try {
        ByteReader in(bytes);
        if (in.text() != identity) return false;
        auto texts = [&](std::vector<std::string> &values) {
            for (auto n = in.number(); n; --n) values.push_back(in.text());
        };
        texts(plan.modules), texts(plan.ownModules), texts(plan.buildFolders);
        for (auto n = in.number(); n; --n) {
            Watch w;
            w.path = in.text(), w.key.size = in.number(), w.key.time = std::int64_t(in.number()), w.names = in.number();
            plan.watches.push_back(std::move(w));
        }
        for (auto n = in.number(); n; --n) {
            UnreadProject u;
            u.path = in.text(), u.target = duck::Target(in.number()), u.whole = in.number() != 0, u.message = in.text();
            plan.unread.push_back(std::move(u));
        }
        for (auto n = in.number(); n; --n) {
            PlannedFile f;
            f.path = in.text(), f.role = FileRole(in.number()), f.module = in.text(), f.ownModule = in.text(), f.defines = in.text();
            plan.files.push_back(std::move(f));
        }
        auto numbers = [&] {
            std::vector<std::uint32_t> values;
            for (auto n = in.number(); n; --n) values.push_back(std::uint32_t(in.number()));
            return values;
        };
        for (auto n = in.number(); n; --n) {
            PlannedProject p;
            p.path = in.text(), p.target = duck::Target(in.number()), p.web = in.number() != 0;
            plan.projects.push_back(std::move(p));
        }
        for (auto n = in.number(); n; --n) plan.sourceSets.push_back(numbers());
        for (auto n = in.number(); n; --n) {
            PlannedBuild b;
            b.project = std::uint32_t(in.number()), b.module = in.text(), b.defines = in.text(), b.sources = std::uint32_t(in.number());
            b.depends = numbers(), b.entry = in.number() != 0;
            plan.builds.push_back(std::move(b));
        }
        return true;
    } catch (const std::exception &) {
        return false;
    }
}

bool reportUnread(const Plan &plan, std::ostream &error) {
    bool any = false;
    for (const auto &project : plan.unread)
        if (project.whole) error << "duckq: left out, as it cannot be read: " << describe(project) << '\n', any = true;
    return any;
}
} // namespace duckq
