#pragma once
// Reads a .dkp project file: its modules, their sources and dependencies, and
// the projects it references. Shared by the build tool (duck) and the query
// tool (duckq), so both see a project the same way.
#include "vendor/tomlplusplus/toml.hpp"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <functional>
#include <map>
#include <regex>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace duckbuild {
namespace fs = std::filesystem;
using Strings = std::vector<std::string>;
using Paths = std::vector<fs::path>;

[[noreturn]] inline void fail(const std::string& message) { throw std::runtime_error(message); }
inline std::string lower(std::string value) {
    for (char& c : value) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return value;
}
inline const toml::table& table(const toml::node* node, const Strings& allowed, const std::string& location) {
    if (!node || !node->is_table()) fail(location + " must be a table");
    const auto& result = *node->as_table();
    for (const auto& [key, value] : result) {
        (void)value;
        if (std::find(allowed.begin(), allowed.end(), key.str()) == allowed.end())
            fail(location + ": unknown keys: " + std::string(key.str()));
    }
    return result;
}
inline std::string string(const toml::node* node, const std::string& location) {
    auto result = node ? node->value<std::string>() : std::nullopt;
    if (!result || result->empty()) fail(location + " must be a nonempty string");
    return *result;
}
inline Strings strings(const toml::node* node, const std::string& location, bool required = false) {
    if (!node && !required) return {};
    if (!node || !node->is_array()) fail(location + " must be an array of nonempty strings");
    Strings result;
    std::set<std::string> unique;
    for (const auto& item : *node->as_array()) {
        auto value = string(&item, location);
        if (!unique.insert(value).second) fail(location + " contains duplicates");
        result.push_back(value);
    }
    return result;
}
inline std::string name(const std::string& value, const std::string& location) {
    static const std::regex valid("[A-Za-z][A-Za-z0-9_-]*"), reserved("con|prn|aux|nul|com[1-9]|lpt[1-9]");
    if (!std::regex_match(value, valid))
        fail(location + " must start with a letter and contain only letters, digits, _ or -");
    if (std::regex_match(lower(value), reserved))
        fail(location + " is a reserved filename");
    return value;
}

// Match one path component. Recursive ** is handled separately so **/*.dk
// includes files directly in the directory as well as in its descendants.
inline bool match(const std::string& pattern, const std::string& filename) {
    if (!filename.empty() && filename[0] == '.' && (pattern.empty() || pattern[0] != '.')) return false;
    // Matched directly rather than through std::regex: building a regex for
    // every file name made reading a large project take a tenth of a second.
    auto same = [](char a, char b) {
#ifdef _WIN32
        return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
#else
        return a == b;
#endif
    };
    // Whether the one-character element at pattern[p] (a literal, ?, or a
    // [set]) matches c; `next` is set past it.
    auto element = [&](size_t p, char c, size_t& next) {
        if (pattern[p] == '?') {
            next = p + 1;
            return true;
        }
        if (pattern[p] == '[') {
            const auto end = pattern.find(']', p + (p + 1 < pattern.size() && pattern[p + 1] == '!' ? 2 : 1));
            if (end != std::string::npos) {
                size_t k = p + 1;
                const bool negate = pattern[k] == '!';
                if (negate) ++k;
                bool in = false;
                for (; k < end; ++k) {
                    if (k + 2 < end && pattern[k + 1] == '-') {
                        auto low = pattern[k], high = pattern[k + 2];
                        auto value = c;
#ifdef _WIN32
                        low = char(std::tolower(static_cast<unsigned char>(low)));
                        high = char(std::tolower(static_cast<unsigned char>(high)));
                        value = char(std::tolower(static_cast<unsigned char>(value)));
#endif
                        in = in || (value >= low && value <= high);
                        k += 2;
                    } else in = in || same(pattern[k], c);
                }
                next = end + 1;
                return in != negate;
            }
        }
        next = p + 1;
        return same(pattern[p], c);
    };
    // Backtracking over the last star.
    size_t p = 0, t = 0, star = std::string::npos, resume = 0;
    while (t < filename.size()) {
        size_t next;
        if (p < pattern.size() && pattern[p] == '*') {
            star = p++;
            resume = t;
        } else if (p < pattern.size() && element(p, filename[t], next)) {
            p = next;
            ++t;
        } else if (star != std::string::npos) {
            p = star + 1;
            t = ++resume;
        } else return false;
    }
    while (p < pattern.size() && pattern[p] == '*') ++p;
    return p == pattern.size();
}

// What reading projects touched, for a caller that reads several variants of
// one project or wants to know later whether reading again would differ.
// duckq sets one; the build tool reads once and needs none.
struct ReadLog {
    std::map<fs::path, Paths> globs; // What each pattern matched, so its folders are walked once.
    // Called before a project file, a searched folder or a fixed part of a
    // pattern is looked at, which may be missing.
    std::function<void(const fs::path&)> touched;
};
inline ReadLog* readLog = nullptr;

// The files a full pattern matches, as canonical paths. Asking the system for
// a canonical path is slow, so it happens once for the folder where the search
// starts; below it, a name read from a folder is already exact.
inline Paths walkGlob(const fs::path& full) {
    Paths components;
    for (const auto& component : full.relative_path()) components.push_back(component);
    Paths result;
    std::set<fs::path> active;
    // `real` is the canonical path of an existing folder, or empty when current
    // has not been looked at yet.
    std::function<void(const fs::path&, fs::path, size_t)> walk = [&](const fs::path& current, fs::path real, size_t index) {
        if (index == components.size()) {
            if (readLog && readLog->touched) readLog->touched(current);
            if (fs::is_regular_file(current)) result.push_back(fs::canonical(current));
            return;
        }
        auto part = components[index].u8string();
        if (part.find_first_of("*?[") == std::string::npos) {
            walk(current / components[index], {}, index + 1);
            return;
        }
        if (readLog && readLog->touched) readLog->touched(current);
        if (part == "**") walk(current, real, index + 1);
        if (real.empty()) {
            if (!fs::is_directory(current)) return;
            real = fs::canonical(current);
        }
        if (!active.insert(real).second) return; // Stop recursive symlink loops.
        for (const auto& item : fs::directory_iterator(current)) {
            auto filename = item.path().filename().u8string();
            size_t next = index;
            if (part == "**") {
                if (filename.empty() || filename[0] == '.') continue;
            } else if (match(part, filename)) next = index + 1;
            else continue;
            // The folder listing already tells what an item is, unless it is a link.
            const auto type = item.symlink_status().type();
            if (type == fs::file_type::regular) {
                if (next == components.size() || (part == "**" && index + 1 == components.size())) result.push_back(real / item.path().filename());
            } else if (type == fs::file_type::directory) {
                if (next < components.size()) walk(item.path(), real / item.path().filename(), next);
            } else walk(item.path(), {}, next);
        }
        active.erase(real);
    };
    walk(full.root_path(), {}, 0);
    return result;
}
inline Paths glob(const fs::path& root, const std::string& pattern) {
    auto full = fs::absolute(root / fs::u8path(pattern));
    if (!readLog) return walkGlob(full);
    auto found = readLog->globs.find(full);
    if (found == readLog->globs.end()) found = readLog->globs.emplace(full, walkGlob(full)).first;
    return found->second;
}

// What reading a project depends on: the file, the target (which picks what
// {system} names in source patterns) and the modules switched on or off.
struct ProjectOptions {
    fs::path project;
    std::string target = "native";
    Strings enable, disable;
};
struct Link {
    Strings libraries, directories;
    explicit Link(const toml::table& config, const std::string& location)
        : libraries(strings(config.get("libraries"), location + ".libraries")),
          directories(strings(config.get("library_paths"), location + ".library_paths")) {}
};
struct Module : Link {
    Strings patterns, depends;
    bool enabled = true;
    Module(const toml::table& config, const std::string& id) : Link(config, id),
        patterns(strings(config.get("sources"), id + ".sources", true)),
        depends(strings(config.get("depends"), id + ".depends")) {
        if (patterns.empty()) fail(id + ".sources cannot be empty");
        if (auto node = config.get("enabled")) {
            if (!node->is_boolean()) fail(id + ".enabled must be true or false");
            enabled = *node->value<bool>();
        }
    }
};

class ProjectFile {
public:
    fs::path root, buildDir;
    std::string projectName, entry;
    std::map<std::string, std::string> toolchain;
    // What {system} in a source pattern names: the folder of the target's
    // system code, so one project file serves every system.
    std::string system;
    std::map<std::string, Module> modules;
    std::set<std::string> ownModules;
    Strings order;
    Link link{toml::table{}, "link"};

    explicit ProjectFile(const ProjectOptions& options, std::set<fs::path> activeProjects = {}) {
        auto path = fs::weakly_canonical(fs::absolute(options.project));
        if (lower(path.extension().u8string()) != ".dkp") fail("project file must have the .dkp extension");
        if (!activeProjects.insert(path).second) fail("project reference cycle: " + path.u8string());
        root = path.parent_path();
        if (readLog && readLog->touched) readLog->touched(path);
#ifdef _WIN32
        const std::string host = "Windows";
#else
        const std::string host = "Linux";
#endif
        system = options.target == "native" ? host : options.target == "wasm64" ? "Web" : "Linux";
        auto data = toml::parse_file(path.u8string());
        table(&data, {"version", "project", "modules", "toolchain", "link", "references"}, "project file");
        auto version = data.get("version");
        if (!version || !version->is_integer() || version->value<int64_t>() != 1)
            fail("project file requires version = 1");
        const auto& config = table(data.get("project"), {"name", "entry", "build_dir", "kind"}, "project");
        projectName = name(string(config.get("name"), "project.name"), "project.name");
        auto kind = config.contains("kind") ? string(config.get("kind"), "project.kind") : "executable";
        if (kind != "executable" && kind != "library") fail("project.kind must be executable or library");
        if (kind == "library") {
            if (config.contains("entry")) fail("library project cannot have an entry module");
        } else entry = name(string(config.get("entry"), "project.entry"), "project.entry");
        buildDir = fs::weakly_canonical(root / fs::u8path(config.contains("build_dir") ?
            string(config.get("build_dir"), "project.build_dir") : ".duck/build"));
        if (auto tools = data.get("toolchain")) {
            for (const auto& [key, value] : table(tools, {"compiler", "clang", "emcc", "linux_sysroot", "linux_arm64_sysroot"}, "toolchain"))
                toolchain[std::string(key.str())] = string(&value, "toolchain." + std::string(key.str()));
        }
        if (auto node = data.get("link")) link = Link(table(node, {"libraries", "library_paths"}, "link"), "link");
        auto node = data.get("modules");
        if (!node || !node->is_table() || node->as_table()->empty())
            fail("modules must contain at least one module table");
        std::vector<std::pair<toml::source_position, std::string>> declarations;
        for (const auto& [key, value] : *node->as_table()) {
            auto id = name(std::string(key.str()), "module name");
            const auto& module = table(&value, {"sources", "depends", "enabled", "libraries", "library_paths"}, "modules." + id);
            modules.emplace(id, Module(module, id));
            ownModules.insert(id);
            declarations.emplace_back(value.source().begin, id);
        }
        if (!entry.empty() && !modules.count(entry)) fail("entry module '" + entry + "' does not exist");
        // References contribute separately compiled modules, never an executable entry.
        for (const auto& reference : strings(data.get("references"), "references")) {
            ProjectOptions childOptions;
            childOptions.project = root / fs::u8path(reference);
            childOptions.target = options.target;
            ProjectFile child(childOptions, activeProjects);
            if (!child.entry.empty()) fail("referenced project must be a library: " + reference);
            auto rebaseLink = [&](Link& value) {
                for (auto& directory : value.directories)
                    directory = (child.root / fs::u8path(directory)).u8string();
                for (auto& library : value.libraries) {
                    auto ext = lower(fs::u8path(library).extension().u8string());
                    if (library.find_first_of("/\\") != std::string::npos ||
                        ext == ".lib" || ext == ".a" || ext == ".so" || ext == ".dylib" || ext == ".o" || ext == ".obj")
                        library = (child.root / fs::u8path(library)).u8string();
                }
            };
            for (const auto& id : child.order) {
                auto module = child.modules.at(id);
                for (auto& pattern : module.patterns) pattern = (child.root / fs::u8path(pattern)).u8string();
                rebaseLink(module);
                if (!modules.emplace(id, std::move(module)).second)
                    fail("duplicate module from project reference: " + id);
                declarations.emplace_back(toml::source_position{}, id);
            }
            rebaseLink(child.link);
            link.libraries.insert(link.libraries.end(), child.link.libraries.begin(), child.link.libraries.end());
            link.directories.insert(link.directories.end(), child.link.directories.begin(), child.link.directories.end());
        }
        for (const auto& id : options.enable)
            if (std::find(options.disable.begin(), options.disable.end(), id) != options.disable.end())
                fail("a module cannot be both enabled and disabled");
        for (bool enabled : {true, false}) {
            for (const auto& id : enabled ? options.enable : options.disable) {
                if (!modules.count(id)) fail("unknown module '" + id + "'");
                modules.at(id).enabled = enabled;
            }
        }
        for (const auto& [id, module] : modules) {
            for (const auto& dependency : module.depends) {
                if (!modules.count(dependency)) fail("module '" + id + "' depends on missing module '" + dependency + "'");
                if (dependency == entry) fail("module '" + id + "' cannot depend on entry module '" + dependency + "'");
            }
        }
        Strings active;
        std::set<std::string> done;
        std::function<void(const std::string&)> visit = [&](const std::string& id) {
            if (std::find(active.begin(), active.end(), id) != active.end()) {
                std::string cycle;
                for (const auto& step : active) cycle += step + " -> ";
                fail("module dependency cycle: " + cycle + id);
            }
            if (done.count(id)) return;
            active.push_back(id);
            for (const auto& dependency : modules.at(id).depends) visit(dependency);
            active.pop_back();
            done.insert(id);
            order.push_back(id);
        };
        std::sort(declarations.begin(), declarations.end());
        for (const auto& declaration : declarations) visit(declaration.second);
    }

    std::vector<std::pair<std::string, Paths>> plan(const std::string& target) const {
        if (!target.empty() && !modules.count(target)) fail("unknown module '" + target + "'");
        if (target.empty() && !entry.empty() && !modules.at(entry).enabled) fail("entry module cannot be disabled for an executable build");
        std::set<std::string> selected;
        std::function<void(const std::string&)> select = [&](const std::string& id) {
            const auto& module = modules.at(id);
            if (!module.enabled) fail("required module '" + id + "' is disabled; enable it or disable its dependents");
            if (!selected.insert(id).second) return;
            for (const auto& dependency : module.depends) select(dependency);
        };
        if (!target.empty()) select(target);
        else for (const auto& id : order) if (modules.at(id).enabled) select(id);
        std::map<fs::path, std::string> owners;
        std::vector<std::pair<std::string, Paths>> result;
        for (const auto& id : order) {
            if (!selected.count(id)) continue;
            std::set<fs::path> files;
            for (auto pattern : modules.at(id).patterns) {
                for (size_t at; (at = pattern.find("{system}")) != std::string::npos;) pattern.replace(at, 8, system);
                auto matches = glob(root, pattern);
                if (matches.empty()) fail("module '" + id + "': source pattern matches no files: " + pattern);
                for (const auto& path : matches) {
                    if (lower(path.extension().u8string()) != ".dk") fail("module '" + id + "': source is not a .dk file: " + path.u8string());
                    auto [owner, inserted] = owners.emplace(path, id);
                    if (!inserted && owner->second != id) fail("source '" + path.u8string() + "' belongs to both '" + owner->second + "' and '" + id + "'");
                    files.insert(path);
                }
            }
            result.emplace_back(id, Paths(files.begin(), files.end()));
        }
        return result;
    }
};
} // namespace duckbuild
