#pragma once
// What the compiler knows about the project: every module checked as duck
// build would compile it, without making any code. Interfaces of dependencies
// are made here from the sources as they are now, never taken from a build.
#include "Index.h"
#include "Links.h"
#include <functional>
#include <map>
#include <memory>
#include <optional>

namespace duckq {
// One error, as duckc prints it.
struct Problem {
    std::string path; // Of its file, or empty when it is about none of the project's.
    int line = 0, column = 0;
    std::string message; // Its first line, without the position.
    std::string text;    // All of it, with the source line and notes.
};
// A module checked one way. Builds that read the same things share one.
struct CheckedBuild {
    std::uint64_t key = 0; // Of everything it was made from.
    std::vector<Problem> problems;
    // Other modules cannot trust what this one declares: a file does not
    // parse, or its declarations have errors.
    bool broken = false;
    // A module it uses is broken, so only its syntax errors are known.
    bool unsure = false;
    // A file here or in a module it uses could not be lexed, so some
    // containers and macros are not even known by name.
    bool nameless = false;
    ModuleLinks links;          // Not known() when its declarations have errors.
    std::string interface;      // What its dependents read.
    std::uint64_t declares = 0; // Of the interface without its line numbers.
    // Of all that code in one of its files can see of everything else. While
    // it stays the same, a file that did not change has the same links.
    std::uint64_t surroundings = 0;
    std::vector<std::uint64_t> settled; // The files without errors, each by its path and key; sorted.
};

class Model {
public:
    explicit Model(Index &index) : index(index) {}
    // The builds that matter for a system: each project's own, or with a
    // target named, every project built for that.
    std::vector<std::uint32_t> chosen(std::optional<duck::Target> target) const;
    // Checks builds and all they depend on. Afterwards of() has their results.
    void check(const std::vector<std::uint32_t> &builds);
    const CheckedBuild &of(std::uint32_t build) const { return *results.at(build); }
    // Puts what was checked into files, for the next duckq. Nothing to do
    // without an index folder. The result is safe to run on another thread
    // while this model is used.
    std::function<void()> unsaved();
    // "hellfeather in Hellfeather.Web.dkp", for people.
    std::string describe(std::uint32_t build) const;

private:
    Index &index;
    std::map<std::uint64_t, std::shared_ptr<CheckedBuild>> known; // By key; those of the last check stay.
    std::map<std::uint32_t, std::shared_ptr<CheckedBuild>> results;
    std::map<fs::path, std::shared_ptr<CheckedBuild>> latest;     // By fileOf: what the next check starts from.
    std::vector<std::pair<fs::path, std::shared_ptr<CheckedBuild>>> unwritten;

    bool registered = false;
    void registerPaths();
    // Where a build's result is kept: one file for each, replaced when it changes.
    fs::path fileOf(std::uint32_t build) const;
    std::uint64_t keyOf(const PlannedBuild &build) const;
    // Safe to run for several builds at once. It never throws. Takes over
    // what still holds of an earlier result for the same module, if any.
    std::shared_ptr<CheckedBuild> run(const PlannedBuild &build, const CheckedBuild *earlier, size_t workers) const;
};
} // namespace duckq
