#include "Frontend.h"
#include <fstream>
#include <iostream>

// Build the standard module with the same front end, interface writer and code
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
        duck::Frontend loader({{argv[1]}}, argv[2]);
        duck::SourceTexts texts;
        loader.lexAll(texts);
        auto parsed = std::move(loader.parseAll(true).front());
        if (parsed.failure) std::rethrow_exception(parsed.failure);
        auto ir = duck::compileModule(parsed.unit, {}, false, true, false, target);
        auto interface = duck::writeInterface("", {std::move(parsed.interface)});
        std::ofstream module(argv[2], std::ios::binary), header(argv[3], std::ios::binary);
        return !(module << ir).flush() || !(header << interface).flush();
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
