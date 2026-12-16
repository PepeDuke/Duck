#pragma once
// What programs see of the standard libraries: their interfaces, which this
// library holds as text. duckc and duckq both declare them through here.
#include "Frontend.h"
#include "Libraries.h"
#include "Pipeline.h"

namespace duck::standard {
// The libraries whose types the program names. A container of its own with the
// same name ("#{Crypto" when it has only a static block) is not the standard one.
LibrarySet usedLibraries(const Inputs &inputs, Target target);
// A library's interface for a target, or null when this was built without it.
const char *interfaceText(Library library, Target target);
// Declares the used libraries to the program, or throws why it cannot have one.
void addLibraries(Inputs &inputs, LibrarySet used, Target target);
} // namespace duck::standard
