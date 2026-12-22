#pragma once
// Which files a query covers: the project files found from the working folder,
// and every source their modules list.
#include "Facts.h"
#include "Pipeline.h"
#include <filesystem>

namespace duckq {
namespace fs = std::filesystem;

// What to load, from -p and --refs.
struct LoadOptions {
    fs::path project; // A .dkp, a folder or a .dk file; empty to look from the working folder.
    bool references = false;
    bool cache = true; // Read and write .duck/index; off with --no-cache.
};
// The project files, or the folder or file, a query is about. Finding it
// takes a few folder listings, so it is done for every query.
struct Selection {
    std::vector<fs::path> projects; // Every .dkp searched together; empty without one.
    fs::path origin;                // The folder (or single .dk file) searched otherwise.
    fs::path folder;                // Where .duck/index belongs; empty for a single file, which has none.

    // Throws std::runtime_error when options.project does not exist.
    static Selection find(const LoadOptions &options, const fs::path &workingFolder);
    // Throws std::runtime_error when nothing was named with -p and no project
    // file is in the folder or above it: any folder of folders would do otherwise.
    void needProject(const LoadOptions &options, const fs::path &workingFolder) const;
    std::string identity() const;   // The same for every query about the same thing.
    fs::path indexFile() const;     // .duck/index/<hash>.dkqi
};

enum class FileRole : std::uint8_t {
    Source,
    Standard, // The standard library, read only for its container names.
};
struct PlannedFile {
    std::string path; // Canonical, UTF-8.
    FileRole role = FileRole::Source;
    std::string module;    // The first module listing it.
    std::string ownModule; // The first one of the project itself, not of a referenced one; may be empty.
    // The flags #if sees in it, one NAME=VALUE per line: its project's, as a
    // debug build has them. Those that differ between the projects listing it
    // are left out, as having no one value. Facts made with other ones are out of date.
    std::string defines;
};
// One way a project is built: all of its modules for one system.
struct PlannedProject {
    std::string path;
    duck::Target target = duck::HostTarget;
    bool web = false; // It has [web] settings, so it is meant for a browser.
};
// One module of a project, as duck build would compile it.
struct PlannedBuild {
    std::uint32_t project = 0; // In Plan::projects.
    std::string module;
    std::string defines;       // As PlannedFile::defines, but only this project's.
    std::uint32_t sources = 0; // In Plan::sourceSets; many builds share one.
    std::vector<std::uint32_t> depends; // Other builds, each before this one.
    bool entry = false;
};
// A project file that could not be read for a system, so nothing here covers it.
struct UnreadProject {
    std::string path;
    duck::Target target = duck::HostTarget;
    bool whole = true; // Not for any other system either.
    std::string message;
};
struct Plan {
    std::vector<PlannedFile> files;
    std::vector<PlannedProject> projects;
    std::vector<PlannedBuild> builds;
    std::vector<std::vector<std::uint32_t>> sourceSets; // Places in `files`.
    std::vector<std::string> modules, ownModules;
    std::vector<std::string> buildFolders; // Where duckc may have left facts.
    // Everything the plan was read from: project files, the folders searched
    // for sources, and places looked at where nothing was. The plan holds
    // while none of them changes; adding or removing a file changes its folder.
    // Saving a file can touch its folder too, so a folder also has a hash of
    // the names in it, which decides when its time has changed. A source that
    // is listed by name has 1: only its being there matters.
    struct Watch { std::string path; FileKey key; std::uint64_t names = 0; };
    std::vector<Watch> watches;
    std::vector<UnreadProject> unread;

    // Throws std::runtime_error when no project can be read.
    static Plan read(const Selection &selection);
    bool current(); // Takes over new times of what holds the same names.

    std::string save(const std::string &identity) const;
    // False when the bytes are not a plan of this selection.
    static bool load(const std::string &bytes, const std::string &identity, Plan &plan);
};
// Names each project that could not be read at all. False when there is none.
bool reportUnread(const Plan &plan, std::ostream &error);
} // namespace duckq
