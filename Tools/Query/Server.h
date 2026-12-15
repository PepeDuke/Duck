#pragma once
// `duckq serve`: one process that keeps a project's index, facts and syntax
// trees in memory and answers other duckq processes on this computer. It looks
// at every file's time on each request, so an answer is never out of date.
#include "Command.h"

namespace duckq {
// Serves until stopped or idle for half an hour, or with --stop asks the
// server of that project to end. Returns the exit status.
int serve(const std::vector<std::string> &arguments);

// Has the running server answer. False when there is none, it is another
// build, or it fails before answering: then run the command here.
struct Answer {
    int status = 0;
    std::string out, error;
};
bool askServer(const std::vector<std::string> &arguments, const fs::path &workingFolder, const std::string &input, Answer &answer);
} // namespace duckq
