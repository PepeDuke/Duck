#include "Frontend.h"
#include <filesystem>
#include <fstream>
#include <iostream>

// Build the standard module with the same front end, interface writer and code
// generator as application modules, before linking the user-facing compiler.
// Usage: duck_std_compiler SOURCE.dk... OUTPUT.ll OUTPUT.dki [wasm64|windows|linux]
int main(int argc, char **argv) {
    std::vector<std::string> sources;
    int next = 1;
    for (; next < argc && std::filesystem::u8path(argv[next]).extension() == ".dk"; ++next) sources.push_back(argv[next]);
    if (sources.empty() || (argc - next != 2 && argc - next != 3)) return 1;
    const char *const output = argv[next], *const interfaceOutput = argv[next + 1];
    auto target = duck::HostTarget;
    if (argc - next == 3) {
        const std::string name = argv[next + 2];
        if (name == "wasm64") target = duck::Target::Wasm64;
        else if (name == "windows") target = duck::Target::Windows;
        else if (name == "linux") target = duck::Target::Linux;
        else return 1;
    }
    try {
        std::vector<duck::InputFile> files;
        for (const auto &source : sources) {
            files.emplace_back();
            files.back().path = source;
        }
        duck::Frontend loader(std::move(files), output);
        duck::SourceTexts texts;
        loader.lexAll(texts);
        std::vector<duck::Program> units;
        std::vector<std::vector<duck::Token>> interfaces;
        for (auto &parsed : loader.parseAll(true)) {
            if (parsed.failure) std::rethrow_exception(parsed.failure);
            units.push_back(std::move(parsed.unit));
            interfaces.push_back(std::move(parsed.interface));
        }
        auto ir = duck::compileModule(duck::combineUnits(std::move(units)), {}, false, true, false, target);
        auto interface = duck::writeInterface("", interfaces);
        std::ofstream module(output, std::ios::binary), header(interfaceOutput, std::ios::binary);
        return !(module << ir).flush() || !(header << interface).flush();
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
