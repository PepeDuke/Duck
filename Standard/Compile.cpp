#include "Pipeline.h"
#include <fstream>
#include <sstream>
#include <iostream>

// Build the standard module with the same parser, interface writer and code
// generator as application modules, before linking the user-facing compiler.
// Usage: duck_std_compiler SOURCE.dk OUTPUT.ll OUTPUT.dki [wasm64|windows|linux]
int main(int argc, char **argv) {
    if (argc != 4 && argc != 5) return 1;
    auto target = duck::HostTarget;
    if (argc == 5) {
        const std::string name = argv[4];
        if (name == "wasm64") target = duck::Target::Wasm64;
        else if (name == "windows") target = duck::Target::Windows;
        else if (name == "linux") target = duck::Target::Linux;
        else return 1;
    }
    try {
        std::ifstream input(argv[1], std::ios::binary);
        if (!input) return 1;
        std::ostringstream source;
        source << input.rdbuf();
        auto tokens = duck::preprocess(duck::lex(source.str(), duck::registerSource(argv[1])));
        std::set<std::string> names;
        duck::collectContainerNames(tokens, names);
        auto unit = duck::parseKeeping(tokens, names, {});
        auto ir = duck::compileModule(unit, {}, false, true, false, target);
        auto interface = duck::writeInterface("", {duck::interfaceTokens(std::move(tokens), unit)});
        std::ofstream module(argv[2], std::ios::binary), header(argv[3], std::ios::binary);
        return !(module << ir).flush() || !(header << interface).flush();
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
