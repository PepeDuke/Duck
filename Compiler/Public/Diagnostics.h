#pragma once
// Printing rejected programs: the message, then the source line it is about.
// duckc and duckq print errors the same way through this.
#include "Frontend.h"
#include <ostream>

namespace duck {
// The first line of what() is the error; the rest are its notes. A file that
// is not in `sources`, such as a dependency's, is read for its line.
void printError(std::ostream &out, const CompileError &error, const SourceTexts &sources);
// The first twenty, and how many there are when there is more than one.
void printErrors(std::ostream &out, const std::vector<CompileError> &errors, const SourceTexts &sources);
} // namespace duck
