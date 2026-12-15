#pragma once
// One duckq command, from its arguments to its output. The command line runs
// it directly; `duckq serve` runs it for others against an index it keeps.
#include "Index.h"
#include <thread>

namespace duckq {
struct Outcome {
    int status = 0; // 0 found, 1 nothing found, 2 an error.
    // Writes the index file for what this command had to read itself. Started
    // before the output is made; join it before exiting.
    std::thread writer;
};
// `timings` adds how long each phase took to `error`.
// `resident` keeps the index between commands about the same project; null to
// read it for this command only.
struct Resident {
    std::string identity;
    std::unique_ptr<Index> index;
};
Outcome runCommand(const std::vector<std::string> &arguments, const fs::path &workingFolder, std::ostream &out,
                   std::ostream &error, bool timings, Resident *resident = nullptr);

// What a command loads, so a client knows which server to ask. False for a
// command no server should run: help, serve, one with --no-cache, or a mistake.
bool servable(const std::vector<std::string> &arguments, LoadOptions &load);
bool timingsWanted(); // DUCKQ_TIMINGS is set.
} // namespace duckq
