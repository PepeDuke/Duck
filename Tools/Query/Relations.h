#pragma once
// Questions about what is connected to what: uses, callers, calls, what and
// members. The compiler's links answer them exactly. What it could not tell,
// because code has errors or is compiled out, is looked for by name as the
// other queries do, and always told apart.
#include "Model.h"
#include "Output.h"
#include "Request.h"

namespace duckq {
struct RelationOptions {
    std::optional<duck::Target> target;
    bool exact = false; // Leave out what is only found by name.
};
// What to say about the hits of a relation, next to each.
struct RelationAnswer {
    int status = 0;
    std::vector<Hit> hits; // With -r, the code to show; printing is left to the caller then.
};
// Answers request.relation and prints it, or with `read` returns the places.
// Throws std::runtime_error for a question that makes no sense.
RelationAnswer relate(const Request &request, const fs::path &workingFolder, Model &model, Index &index, const RelationOptions &options,
                      const SearchOptions &search, const OutputOptions &output, bool read, std::ostream &out, std::ostream &error);
} // namespace duckq
