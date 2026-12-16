#pragma once
// Everything about a wasm64 build that depends on Emscripten: which emcc it
// is, the standard libraries' web builds, and the link's options.
#include "Libraries.h"
#include "Project.h"
#include <array>
#include <chrono>
#include <functional>

namespace duckbuild {
class WebTarget {
public:
    using Compiled = std::function<void(const std::string& library, std::chrono::steady_clock::duration took)>;

    // Warns when this emcc is not a release Duck is tested with.
    WebTarget(const std::string& emcc, const fs::path& besideCompiler, const WebSettings& settings);

    const Strings& identity() const { return tool; } // emcc's.
    // What the link depends on besides the objects and emcc.
    Strings linkIdentity() const;

    // The libraries used by the module compiled to this IR file.
    static duck::standard::LibrarySet used(const fs::path& ir);

    // The link arguments for the used libraries and the project's [web]
    // settings. A library not yet in output/libraries is compiled in work and
    // published there, and reported to compiled.
    Strings link(duck::standard::LibrarySet used, const fs::path& output, const fs::path& work, bool verbose,
                 const Compiled& compiled) const;

private:
    struct Library {
        bool present = false;
        Paths sources; // .ll, .c and .cpp files, compiled once and kept.
        Paths scripts; // Emscripten JS libraries.
        Strings identity;
    };
    std::string emcc;
    Strings tool;
    fs::path folder; // Beside duckc.
    WebSettings settings;
    std::array<Library, duck::standard::LibraryCount> libraries;

    // Compiles the library's sources into kept unless they are there already.
    void compile(const std::string& name, const Library& library, const fs::path& kept, const fs::path& pending, bool verbose,
                 const Compiled& compiled) const;
};
} // namespace duckbuild
