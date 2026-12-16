#pragma once
// duckq check: every error a build would report, without building.
#include "Model.h"
#include "Output.h"

namespace duckq {
// Returns the exit status: 1 when there are errors.
int check(Model &model, Index &index, std::optional<duck::Target> target, const SearchOptions &search, const OutputOptions &output,
          std::ostream &out, std::ostream &error);
// "native", "windows", "linux" or "wasm64". Throws std::runtime_error for another.
duck::Target targetOf(const std::string &name);
} // namespace duckq
