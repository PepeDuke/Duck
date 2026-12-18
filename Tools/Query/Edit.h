#pragma once
#include <string>
#include <vector>

namespace duckq {
bool isEdit(const std::string &verb);
int edit(const std::vector<std::string> &args, bool (*readInput)(std::string &));
} // namespace duckq
