#include "Web.h"
#include "Keys.h"
#include "Process.h"
#include <charconv>
#include <future>
#include <iostream>

namespace duckbuild {
namespace standard = duck::standard;

// The Emscripten release Duck is tested with.
static constexpr int testedMajor = 7;
static constexpr char testedVersion[] = "7.0.0";

static fs::path objectOf(const fs::path& source) { return fs::u8path(source.filename().u8string() + ".o"); }

WebTarget::WebTarget(const std::string& emccPath, const fs::path& besideCompiler, const WebSettings& web)
    : emcc(emccPath), tool(clangIdentity(emccPath, true)), folder(besideCompiler / standard::webFolder), settings(web) {
    // An SDK update can replace the driver behind the emcc launcher.
    std::string version;
    run({emcc, "--version"}, version);
    tool.push_back(version);
    static const std::regex release("\\) (([0-9]+)\\.[0-9]+\\.[0-9]+)");
    if (std::smatch found; std::regex_search(version, found, release) && std::stoi(found[2]) != testedMajor)
        std::cerr << "duck build: warning: this is Emscripten " << found[1] << "; Duck's web builds are tested with "
                  << testedVersion << std::endl;

    for (const auto& info : standard::libraries) {
        auto& library = libraries[static_cast<size_t>(info.id)];
        const auto own = folder / info.name;
        std::ifstream list(own / standard::webFileList);
        library.present = list.is_open();
        for (std::string line; std::getline(list, line);) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            const auto file = own / fs::u8path(line);
            const auto extension = file.extension();
            if (extension == ".ll" || extension == ".c" || extension == ".cpp") library.sources.push_back(file);
            else if (extension == ".js") library.scripts.push_back(file);
            append(library.identity, toolIdentity(file.u8string())); // Headers too.
        }
    }
}

Strings WebTarget::linkIdentity() const {
    auto parts = settings.arguments();
    for (const auto& library : libraries) append(parts, library.identity);
    return parts;
}

standard::LibrarySet WebTarget::used(const fs::path& ir) {
    const auto line = stampKey(ir);
    const std::string mark = standard::webMark;
    if (line.rfind(mark, 0) != 0) return 0;
    standard::LibrarySet set = 0;
    const auto* end = line.data() + line.size();
    const auto [stop, error] = std::from_chars(line.data() + mark.size(), end, set, 16);
    if (error != std::errc() || stop != end || set >> standard::LibraryCount)
        fail(ir.u8string() + " uses standard libraries this build tool does not know: duck and duckc are from different builds");
    return set;
}

void WebTarget::compile(const std::string& name, const Library& library, const fs::path& kept, const fs::path& pending,
                        bool verbose, const Compiled& compiled) const {
    // Optimized in every profile, as the native libraries are.
    Strings parts{"duck-web-library 1"};
    append(parts, tool);
    append(parts, library.identity);
    const auto key = hashOf(parts);
    const auto stamp = kept / "stamp";
    if (stampKey(stamp) == key && std::all_of(library.sources.begin(), library.sources.end(),
                                              [&](const auto& source) { return fs::is_regular_file(kept / objectOf(source)); }))
        return;

    const auto start = std::chrono::steady_clock::now();
    fs::create_directories(pending);
    fs::create_directories(kept);
    Strings printed(library.sources.size());
    std::vector<std::future<void>> steps;
    for (size_t i = 0; i < library.sources.size(); ++i) {
        const auto& source = library.sources[i];
        Strings command{emcc, "-m64", "-O2", "-c"};
        if (source.extension() == ".cpp") append(command, {"-std=c++17", "-fno-exceptions", "-fno-rtti"});
        append(command, {source.u8string(), "-o", (pending / objectOf(source)).u8string()});
        if (verbose) std::cout << commandLine(command) << std::endl;
        steps.push_back(std::async(std::launch::async, [command, &text = printed[i]] { run(command, text); }));
    }
    std::string failure;
    for (size_t i = 0; i < steps.size(); ++i) {
        try { steps[i].get(); }
        catch (const std::exception& error) { if (failure.empty()) failure = error.what(); }
        std::cerr << printed[i] << std::flush;
    }
    if (!failure.empty()) fail(failure);
    // The old stamp goes first and the new one comes last, so a stamp never
    // describes objects it did not come with.
    fs::remove(stamp);
    for (const auto& source : library.sources) publish(pending / objectOf(source), kept / objectOf(source));
    writeStamp(pending / "stamp", key);
    publish(pending / "stamp", stamp);
    compiled(name, std::chrono::steady_clock::now() - start);
}

Strings WebTarget::link(standard::LibrarySet used, const fs::path& output, const fs::path& work, bool verbose,
                        const Compiled& compiled) const {
    Strings result;
    for (const auto& info : standard::libraries) {
        if (!(used & standard::bit(info.id))) continue;
        const auto& library = libraries[static_cast<size_t>(info.id)];
        const std::string name = info.name;
        if (!library.present)
            fail("the web build of " + name + " is missing: no " + (folder / name / standard::webFileList).u8string() +
                 " (keep the " + standard::webFolder + " folder beside duckc)");
        for (const auto* files : {&library.sources, &library.scripts})
            for (const auto& file : *files)
                if (!fs::is_regular_file(file)) fail("the web build of " + name + " is incomplete: no " + file.u8string());

        const auto kept = output / "libraries" / name;
        compile(name, library, kept, work / "libraries" / name, verbose, compiled);
        if (info.webMemoryGrowth) result.push_back("-sALLOW_MEMORY_GROWTH=1");
        for (const auto& source : library.sources) result.push_back((kept / objectOf(source)).u8string());
        for (const auto& script : library.scripts) append(result, {"--js-library", script.u8string()});
    }
    append(result, settings.arguments()); // After the libraries' own, so the project decides.
    return result;
}
} // namespace duckbuild
