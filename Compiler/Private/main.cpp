#include "Frontend.h"
#include "Diagnostics.h"
#include "Interfaces.h"
#include "../../Tools/Query/Store.h"
#include "Pipeline.h"
#include "Timing.h"
#include "Workers.h"
#include "Libraries.h"
#include "StandardInterfaces.h"
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#undef interface
#else
#include <climits>
#include <unistd.h>
#endif
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>

namespace {

namespace fs = std::filesystem;
namespace standard = duck::standard;

struct Options {
  duck::Target target = duck::HostTarget;
  bool entry = true;
  bool parallel = true;
  bool test = false;
  // Where to write this module's interface file, and the key to record in it.
  std::string interface, interfaceKey;
  // Where to write what duckq keeps about this module's sources.
  std::string queryFacts;
  // This module's --define arguments, sorted and one per line: the facts above
  // only hold for sources preprocessed with the same ones.
  std::string defineText;
  // The standard libraries to link, by Library: the target's libduck_KEY.a or
  // duck_KEY.lib. Empty means the one beside duckc, built for its own system.
  std::array<std::string, standard::LibraryCount> runtimes;
};

std::string libraryKeys() {
  std::string keys;

  for (const auto &info : standard::libraries) keys += (keys.empty() ? "" : ", ") + std::string(info.key);

  return keys;
}

void printHelp() {
  std::cout << "Usage: duckc [--target native|windows|linux|wasm64] [--runtime LIBRARY=PATH ...]\n"
               "             [--library | --test] [--sequential] [--release] [--dependency file.dk]\n"
               " [--import module.dki] [--interface module.dki [--interface-key KEY]]\n"
               " [--query-facts module.dkqi]\n"
               "             [--define NAME=VALUE ...] [--dependency-project] [--dependency-define NAME=VALUE ...]\n"
               "             <source.dk> [more.dk ...] -o <output.ll>\n"
               "Emits LLVM IR; compile and link with clang output.ll -o program\n"
               "(on Linux add -fuse-ld=lld). native, the default, is the system duckc runs on.\n"
               "--runtime names the file of a standard library to link for another target, as in\n"
               "--runtime json=libduck_json.a; duck build passes them. LIBRARY is one of:\n"
            << libraryKeys() << ".\n"
               "--import reads a dependency from its interface file instead of its sources.\n"
               "--interface also writes this module's interface file, recording KEY in it.\n"
               "--query-facts also writes an index of this module's sources for duckq.\n"
               "--define sets a value for #if in this module's sources: true, false, an integer, or\n"
               "text in double quotes. --dependency-define does so for the --dependency files after\n"
               "it, until --dependency-project starts those of another project.\n"
               "--test builds a test runner from the T{ } blocks instead of the "
               "program;\nits executable takes --list and name filters.\n"
               "--sequential keeps every call on the calling thread. At run "
               "time,\nDUCK_WORKERS=n limits threads running Duck code "
               "(default: CPU count).\n"
               "--release destroys at exit only the statics whose cleanup runs a destructor or\n"
               "closes a file, and leaves the rest of their memory to the system.\n";
}

// Flags and inputs may mix freely; the last two arguments are always -o <path>.
std::vector<duck::InputFile> readArguments(int argc, char **argv, Options &options) {
  std::vector<duck::InputFile> inputs;
  duck::Defines own, theirs; // theirs: of the dependencies being read.
  std::shared_ptr<const duck::Defines> shared; // A copy of theirs, for the files it applies to.
  std::vector<std::string> defined;

  for (int i = 1; i < argc - 2; ++i) {
    std::string path = argv[i];

    if (path == "--library") {
      options.entry = false;
      continue;
    }

    if (path == "--test") {
      options.test = true;
      continue;
    }

    if (path == "--target") {
      if (++i >= argc - 2) throw std::runtime_error("--target requires native, windows, linux or wasm64");
      const std::string value = argv[i];
      if (value == "wasm64") options.target = duck::Target::Wasm64;
      else if (value == "native") options.target = duck::HostTarget;
      else if (value == "windows") options.target = duck::Target::Windows;
      else if (value == "linux") options.target = duck::Target::Linux;
      else throw std::runtime_error("unknown target: " + value);
      continue;
    }

    if (path == "--sequential") {
      options.parallel = false;
      continue;
    }

    if (path == "--release") {
      duck::freeStaticsAtExit(false);
      continue;
    }

    if (path == "--runtime") {
      const std::string value = ++i < argc - 2 ? argv[i] : "";
      const auto equals = value.find('=');
      const auto library = std::find_if(standard::libraries.begin(), standard::libraries.end(),
                                        [&](const auto &info) { return value.substr(0, equals) == info.key; });

      if (equals == std::string::npos || equals + 1 == value.size() || library == standard::libraries.end())
        throw std::runtime_error("--runtime requires LIBRARY=PATH, where LIBRARY is one of: " + libraryKeys());

      options.runtimes[static_cast<size_t>(library->id)] = fs::absolute(fs::u8path(value.substr(equals + 1))).generic_u8string();
      continue;
    }

    if (path == "--import" || path == "--interface" || path == "--interface-key" || path == "--query-facts") {
      if (++i >= argc - 2) throw std::runtime_error(path + " requires a value");

      if (path == "--import") inputs.push_back({argv[i], true, true});
      else if (path == "--interface") options.interface = argv[i];
      else if (path == "--query-facts") options.queryFacts = argv[i];
      else options.interfaceKey = argv[i];

      continue;
    }

    if (path == "--define" || path == "--dependency-define") {
      if (++i >= argc - 2) throw std::runtime_error(path + " requires NAME=VALUE");

      if (path == "--define") {
        duck::addDefine(own, argv[i]);
        defined.push_back(argv[i]);
      } else {
        duck::addDefine(theirs, argv[i]);
        shared = nullptr;
      }

      continue;
    }

    if (path == "--dependency-project") {
      theirs.clear();
      shared = nullptr;
      continue;
    }

    const bool dependency = path == "--dependency";

    if (dependency) {
      if (++i >= argc - 2) throw std::runtime_error("--dependency requires a source path");

      path = argv[i];
    }

    inputs.push_back({path, false, dependency});

    if (dependency) {
      if (!shared) shared = std::make_shared<const duck::Defines>(theirs);

      inputs.back().defines = shared;
    }
  }

  // --define may follow the sources it is for.
  const auto module = std::make_shared<const duck::Defines>(std::move(own));

  for (auto &input : inputs)
    if (!input.dependency) input.defines = module;

  std::sort(defined.begin(), defined.end());

  for (const auto &define : defined) options.defineText += define + "\n";

  return inputs;
}

void writeOutput(const fs::path &outputPath, const std::string &ir);

// The front end checks the primary output against each source. Protect the
// other outputs and imported interfaces as well, before opening any output.
void checkOutputs(const std::vector<duck::InputFile> &files, const Options &options, const fs::path &output) {
  std::vector<fs::path> outputs{output};
  if (!options.interface.empty()) outputs.push_back(fs::u8path(options.interface));
  if (!options.queryFacts.empty()) outputs.push_back(fs::u8path(options.queryFacts));

  for (size_t i = 0; i < outputs.size(); ++i) {
    const auto &path = outputs[i];
    std::error_code error;
    for (size_t j = 0; j < i; ++j) {
      const auto a = fs::weakly_canonical(fs::absolute(path));
      const auto b = fs::weakly_canonical(fs::absolute(outputs[j]));
#ifdef _WIN32
      const bool same = CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_EQUAL;
#else
      const bool same = a == b;
#endif
      if (same || fs::equivalent(path, outputs[j], error))
        throw std::runtime_error(path.u8string() + ": compiler outputs must use different paths");
    }

    if (!fs::exists(path, error)) continue;
    for (const auto &file : files)
      if ((i || file.import) && fs::equivalent(fs::path(file.path), path, error))
        throw std::runtime_error(file.path + ": output must not overwrite an input file");
  }
}

// A standard library to link, and the text that identifies it in the module so
// that a rebuilt library changes the module's output. given is the --runtime
// path; without one it is duckc's own, beside the executable.
std::pair<std::string, std::string> runtimeLibrary(const std::string &what, const std::string &given, const char *besideDuckc,
                                                   const char *builtHash) {
  if (!given.empty()) {
    if (!fs::is_regular_file(fs::u8path(given))) throw std::runtime_error(what + " runtime not found: " + given);
    return {given, given + " " + std::to_string(fs::file_size(fs::u8path(given)))};
  }
#ifdef _WIN32
  std::wstring executable(32768, L'\0');
  auto length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
  if (!length || length >= executable.size()) throw std::runtime_error("cannot locate the " + what + " runtime");
  executable.resize(length);
#else
  std::string executable(PATH_MAX, '\0');
  const auto length = readlink("/proc/self/exe", executable.data(), executable.size());
  if (length <= 0 || static_cast<size_t>(length) >= executable.size()) throw std::runtime_error("cannot locate the " + what + " runtime");
  executable.resize(static_cast<size_t>(length));
#endif
  return {(fs::path(executable).parent_path() / besideDuckc).generic_u8string(), builtHash};
}

// Another system's programs link that system's build of a library.
void requireRuntimes(standard::LibrarySet used, const Options &options) {
  if (options.target == duck::Target::Wasm64 || options.target == duck::HostTarget) return;

  for (const auto &info : standard::libraries)
    if (used & standard::bit(info.id) && options.runtimes[static_cast<size_t>(info.id)].empty())
      throw std::runtime_error(std::string(info.name) + " for the " + (options.target == duck::Target::Linux ? "linux" : "windows") +
                               " target needs --runtime " + info.key + "=PATH: that system's " + info.name +
                               " library (duck build finds it beside duckc)");
}

// Names the used libraries in the module, where its link finds them.
void linkLibraries(std::string &ir, standard::LibrarySet used, const Options &options) {
  if (options.target == duck::Target::Wasm64) {
    if (!used) return;

    std::ostringstream mark;
    mark << standard::webMark << std::hex << used << '\n';
    ir.insert(0, mark.str());
    return;
  }

  const bool windows = options.target == duck::Target::Windows;

  for (const auto &info : standard::libraries) {
    if (!(used & standard::bit(info.id))) continue;

    const auto &embedded = standard::embedded[static_cast<size_t>(info.id)];
    const auto [library, hash] = runtimeLibrary(info.name, options.runtimes[static_cast<size_t>(info.id)], embedded.file, embedded.hash);
    std::vector<std::string> archives{library};
    ir += std::string("\n; Duck ") + info.name + " runtime " + hash;

    if (info.quic) {
      const auto engine = fs::u8path(library).parent_path() / standard::quicFile(windows);

      if (!fs::is_regular_file(engine)) throw std::runtime_error(std::string(info.name) + " needs " + engine.u8string());

      archives.push_back(engine.generic_u8string());
      ir += " " + std::to_string(fs::file_size(engine));
    }

    ir += "\n";

    // COFF carries these dependencies through separately compiled Duck
    // modules; ELF carries them as dependent libraries, which lld reads.
    for (const auto &archive : archives)
      if (windows) duck::addLinkerOption(ir, "/DEFAULTLIB:\"" + archive + "\"");
      else duck::addDependentLibrary(ir, archive);

    for (const char *system : windows ? info.windowsLibraries : info.linuxLibraries) {
      if (!system) break;

      if (windows) duck::addLinkerOption(ir, std::string("/DEFAULTLIB:") + system);
      else duck::addDependentLibrary(ir, system);
    }
  }
}

// What duckq keeps about this module's sources, gathered from the lexing and
// parsing done here anyway, so a query after a build has nothing to parse.
class QueryFacts {
  struct Item {
    std::string path; // Canonical, as duckq names files; empty for a dependency.
    duckq::FileKey key;
    duckq::Facts facts;
    std::string text;
  };
  std::vector<Item> items; // By input file.

public:
  // Before the files are read, so a file saved meanwhile never passes for the one read.
  explicit QueryFacts(const std::vector<duck::InputFile> &files) : items(files.size()) {
    for (size_t i = 0; i < files.size(); ++i) {
      if (files[i].dependency) continue;

      std::error_code error;
      const auto path = fs::canonical(fs::path(files[i].path), error);

      if (error) continue;

      items[i].path = path.u8string();
      items[i].key = duckq::fileKey(items[i].path);
    }
  }
  void lexed(size_t i, const duck::SourceFile &source, const std::string &text) {
    auto &item = items[i];

    if (item.path.empty()) return;

    if (duckq::mayBranch(text)) return; // duckq wants the code of every branch, and only one is here.

    item.facts = duckq::lexicalFacts(item.key, text, source.tokens, source.comments, {}, "");
    item.text = text;
  }
  void parsed(const duck::Inputs &inputs, const std::vector<duck::ParsedSource> &results) {
    const duckq::Environment environment(inputs.containerNames, inputs.macros);

    for (size_t s = 0; s < results.size(); ++s) {
      const auto &source = inputs.sources[s];

      if (source.dependency || results[s].failure) continue;

      auto &item = items[source.order.first];

      if (item.facts)
        item.facts = duckq::parsedFacts(item.facts, item.text, {&results[s].unit}, "", environment.seenBy(item.facts.nameHashes));
    }
  }
  // A module without facts still compiles, so a failure is not reported.
  void write(const std::string &path, const std::string &defines) {
    duckq::Store store;
    store.plan = defines;

    for (auto &item : items)
      if (item.facts) store.files.push_back({item.path, item.facts});

    duckq::writeStore(fs::u8path(path), store);
  }
};

std::string compileInputs(duck::Frontend &loader, const Options &options, QueryFacts *queryFacts) {
  auto &inputs = loader.inputs;
  std::vector<duck::Program> units, importedUnits;
  std::vector<std::vector<duck::Token>> interface;

  const auto used = standard::usedLibraries(inputs, options.target);
  requireRuntimes(used, options);
  standard::addLibraries(inputs, used, options.target);
  auto parsed = loader.parseAll(!options.interface.empty());

  if (queryFacts) queryFacts->parsed(inputs, parsed);

  for (size_t i = 0; i < parsed.size(); ++i) {
    if (parsed[i].failure) std::rethrow_exception(parsed[i].failure);

    if (inputs.sources[i].dependency) {
      importedUnits.push_back(std::move(parsed[i].unit));
    } else {
      if (!options.interface.empty()) interface.push_back(std::move(parsed[i].interface));

      units.push_back(std::move(parsed[i].unit));
    }
  }

  if (units.empty()) throw std::runtime_error("at least one source file is required");

  if (options.test && !options.entry) throw std::runtime_error("--test and --library cannot be combined");

  duck::phase("parse");
  auto program = duck::combineUnits(std::move(units));
  auto imports = duck::combineUnits(std::move(importedUnits));

  if (options.test) duck::enableTests(program);

  duck::phase("combine units");
  auto ir = duck::compileModule(program, imports, options.entry && !options.test, options.parallel, options.test, options.target);
  duck::phase("release module state");

  linkLibraries(ir, used, options);
  // Written only once the module compiles, so a dependent never imports one
  // that would not.
  if (!options.interface.empty()) {
    writeOutput(fs::u8path(options.interface), duck::writeInterface(options.interfaceKey, interface));
    duck::phase("write interface");
  }

  // duckc exits once the module is written, and the system reclaims the
  // parsed programs faster than freeing them would: they are left in place.
  new duck::Program(std::move(program));
  new duck::Program(std::move(imports));
  return ir;
}

void writeOutput(const fs::path &outputPath, const std::string &ir) {
  std::ofstream output(outputPath, std::ios::binary);

  if (!output || !(output << ir) || !output.flush())
    throw std::runtime_error(outputPath.string() + ": cannot write output file");
}

} // namespace

int main(int argc, char **argv) {
  if (argc == 2 && std::string(argv[1]) == "--help") {
    printHelp();
    return 0;
  }

  if (argc < 4 || std::string(argv[argc - 2]) != "-o") {
    std::cerr << "Usage: duckc <source.dk> [more.dk ...] -o <output.ll>\n";
    return 1;
  }

  duck::SourceTexts texts;

  try {
    const fs::path outputPath(argv[argc - 1]);
    Options options;
    duck::keepCompileStateUntilExit(true); // This process exits once the module is written.
    auto files = readArguments(argc, argv, options);
    checkOutputs(files, options, outputPath);
    std::optional<QueryFacts> queryFacts;
    duck::FrontendOptions loading;
    loading.workers = duck::Workers;

    if (!options.queryFacts.empty()) {
      queryFacts.emplace(files);
      loading.lexed = [&](size_t i, const duck::SourceFile &source, const std::string &text) { queryFacts->lexed(i, source, text); };
    }

    duck::Frontend loader(std::move(files), outputPath, std::move(loading));
    loader.lexAll(texts);
    duck::phase("read, lex, preprocess");
    const auto ir = compileInputs(loader, options, queryFacts ? &*queryFacts : nullptr);
    duck::phase("release program");
    writeOutput(outputPath, ir);
    duck::phase("write output");

    if (queryFacts) {
      queryFacts->write(options.queryFacts, options.defineText);
      duck::phase("write query facts");
    }

    // The output is written and closed. Ending here skips freeing everything
    // still held (the loader's tokens and texts, the module text) and static
    // teardown, all of which the system reclaims faster at exit.
    std::fflush(nullptr);
    std::_Exit(0);
  } catch (const duck::CompileErrors &e) {
    duck::printErrors(std::cerr, e.errors, texts);
    return 1;
  } catch (const duck::CompileError &e) {
    duck::printError(std::cerr, e, texts);
    return 1;
  } catch (const std::logic_error &e) {
    // map::at, vector::at, and the like: a compiler bug, not a user mistake.
    std::cerr << "duckc: internal compiler error: " << e.what() << '\n';
    return 1;
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
