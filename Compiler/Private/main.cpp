#include "Frontend.h"
#include "../../Tools/Query/Store.h"
#include "Pipeline.h"
#include "Timing.h"
#include "WebHttpInterface.h"
#include "WebJsonInterface.h"
#include "WebInterface.h"
#if defined(DUCK_NET_LIBRARY) || defined(DUCK_CRYPTO_LIBRARY) || defined(DUCK_DB_LIBRARY) || defined(DUCK_HTTP_LIBRARY) || \
    defined(DUCK_JSON_LIBRARY)
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#undef interface
#else
#include <climits>
#include <unistd.h>
#endif
#endif
#ifdef DUCK_NET_LIBRARY
#include "NetInterface.h"
#endif
#ifdef DUCK_CRYPTO_LIBRARY
#include "CryptoInterface.h"
#endif
#ifdef DUCK_DB_LIBRARY
#include "DBInterface.h"
#endif
#ifdef DUCK_HTTP_LIBRARY
#include "HttpInterface.h"
#endif
#ifdef DUCK_JSON_LIBRARY
#include "JsonInterface.h"
#endif
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>

namespace {

namespace fs = std::filesystem;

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
  // The Net runtime library to link: the target's libduck_net.a or
  // duck_net.lib. Empty means the one beside duckc, built for its own system.
  std::string netRuntime;
  // The same for the Crypto runtime: libduck_crypto.a or duck_crypto.lib.
  std::string cryptoRuntime;
  // And for the DB runtime: libduck_db.a or duck_db.lib.
  std::string dbRuntime;
  // And for the Http runtime: libduck_http.a or duck_http.lib.
  std::string httpRuntime;
  // And for the Json runtime: libduck_json.a or duck_json.lib.
  std::string jsonRuntime;
};

const size_t maxReportedErrors = 20;

std::string lineAt(const std::string &text, int number, bool &found) {
  size_t start = 0;

  for (int line = 1; line < number && start != std::string::npos; ++line) {
    start = text.find('\n', start);

    if (start != std::string::npos) ++start;
  }

  found = start != std::string::npos;

  if (!found) return "";

  auto line = text.substr(start, text.find('\n', start) - start);

  if (!line.empty() && line.back() == '\r') line.pop_back();

  return line;
}

// Display columns of line[from, to): tabs print as four spaces, and UTF-8
// continuation bytes take no column of their own.
size_t displayWidth(const std::string &line, size_t from, size_t to) {
  size_t width = 0;

  for (size_t i = from; i < to && i < line.size(); ++i)
    width += line[i] == '\t' ? 4 : (static_cast<unsigned char>(line[i]) & 0xC0) == 0x80 ? 0 : 1;

  return width;
}

// How many bytes of line the token covers, starting at index start.
size_t tokenLength(const duck::Token &token, const std::string &line, size_t start) {
  if (start >= line.size()) return 1;

  if (token.string) {
    const char quote = line[start];
    size_t i = start + 1;

    while (i < line.size() && line[i] != quote) i += line[i] == '\\' ? 2 : 1;

    return std::min(i + 1, line.size()) - start;
  }

  if (line.compare(start, token.text.size(), token.text) == 0) return token.text.size();

  // A call token holds its qualified name but sits on the member, as in p.Get.
  const auto member = token.text.substr(token.text.rfind('.') + 1);
  return line.compare(start, member.size(), member) == 0 ? member.size() : 1;
}

// Prints the token's source line with a caret under the token. A location
// with no source text behind it, or on a blank line, prints nothing.
void printSourceLine(const duck::Token &token, const duck::SourceTexts &sources) {
  if (token.text.empty() || token.line < 1 || token.column < 1) return;

  // A dependency read from its interface file was never loaded as text.
  static duck::SourceTexts imported;
  const auto &path = duck::sourcePath(token.source);
  auto source = sources.find(path);

  if (source == sources.end()) {
    source = imported.find(path);

    if (source == imported.end()) {
      std::ifstream input(path, std::ios::binary);

      if (!input) return;

      std::ostringstream text;
      text << input.rdbuf();
      source = imported.emplace(path, text.str()).first;
    }
  }

  bool found = false;
  const auto line = lineAt(source->second, token.line, found);

  if (!found || line.find_first_not_of(" \t") == std::string::npos) return;

  std::string shown;

  for (char c : line) shown += c == '\t' ? std::string(4, ' ') : std::string(1, c);

  const size_t start = size_t(token.column) - 1;
  const size_t length = tokenLength(token, line, start);
  const size_t pad = displayWidth(line, 0, start) + (start > line.size() ? start - line.size() : 0);
  const size_t width = std::max<size_t>(1, displayWidth(line, start, start + length));
  auto number = std::to_string(token.line);
  number.insert(0, number.size() < 5 ? 5 - number.size() : 0, ' ');
  std::cerr << number << " | " << shown << '\n'
            << std::string(number.size(), ' ') << " | " << std::string(pad, ' ') << '^' << std::string(width - 1, '~')
            << '\n';
}

// The first line of what() is the error; the rest are its notes.
void printError(const duck::CompileError &error, const duck::SourceTexts &sources) {
  const std::string text = error.what();
  const auto newline = text.find('\n');
  std::cerr << text.substr(0, newline) << '\n';
  printSourceLine(error.token, sources);

  if (newline != std::string::npos) std::cerr << text.substr(newline + 1) << '\n';
}

void printErrors(const std::vector<duck::CompileError> &errors, const duck::SourceTexts &sources) {
  for (size_t i = 0; i < errors.size() && i < maxReportedErrors; ++i) printError(errors[i], sources);

  if (errors.size() > 1)
    std::cerr << errors.size() << " errors"
              << (errors.size() > maxReportedErrors ? " (showing the first " + std::to_string(maxReportedErrors) + ")" : "")
              << '\n';
}

void printHelp() {
  std::cout << "Usage: duckc [--target native|windows|linux|wasm64] [--net-runtime LIBRARY] [--crypto-runtime LIBRARY]\n"
               "             [--db-runtime LIBRARY] [--http-runtime LIBRARY]\n"
               "             [--json-runtime LIBRARY] [--library | --test] [--sequential] [--release] [--dependency file.dk]\n"
               " [--import module.dki] [--interface module.dki [--interface-key KEY]]\n"
               " [--query-facts module.dkqi]\n"
               "             [--define NAME=VALUE ...] [--dependency-project] [--dependency-define NAME=VALUE ...]\n"
               "             <source.dk> [more.dk ...] -o <output.ll>\n"
               "Emits LLVM IR; compile and link with clang output.ll -o program\n"
               "(on Linux add -fuse-ld=lld). native, the default, is the system duckc runs on.\n"
               "--net-runtime names the Net library to link for another target (duck build passes it),\n"
               "--crypto-runtime the Crypto library, --db-runtime the DB library,\n"
               "--http-runtime the Http library and --json-runtime the Json library.\n"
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

    if (path == "--net-runtime" || path == "--crypto-runtime" || path == "--db-runtime" || path == "--http-runtime" ||
        path == "--json-runtime") {
      if (++i >= argc - 2) throw std::runtime_error(path + " requires a library path");
      (path == "--net-runtime"      ? options.netRuntime
       : path == "--crypto-runtime" ? options.cryptoRuntime
       : path == "--db-runtime"     ? options.dbRuntime
       : path == "--http-runtime"   ? options.httpRuntime
                                    : options.jsonRuntime) =
          fs::absolute(fs::u8path(argv[i])).generic_u8string();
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

#if defined(DUCK_NET_LIBRARY) || defined(DUCK_CRYPTO_LIBRARY) || defined(DUCK_DB_LIBRARY) || defined(DUCK_HTTP_LIBRARY) || defined(DUCK_JSON_LIBRARY)
// A standard runtime library to link, and the text that identifies it in the
// module so that a rebuilt runtime changes the module's output. given is the
// --net-runtime or --crypto-runtime path; without one it is duckc's own,
// beside the executable.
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
#endif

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

  const bool webNet = options.target == duck::Target::Wasm64 && std::any_of(inputs.sources.begin(), inputs.sources.end(), [&](const duck::SourceFile &file) {
    return std::any_of(file.tokens.begin(), file.tokens.end(), [&](const duck::Token &t) {
      return !t.string && (t.text == duck::Tok::Net || t.text == duck::Tok::NetReceiveEvent || t.text == duck::Tok::WebTransportSession ||
                           t.text == duck::Tok::WebTransportStream) && !inputs.containerNames.count(t.text);
    });
  });
  if (webNet) duck::addInterface(inputs, webInterface, "<standard WebTransport>");
  // The Net runtime is a native library built with duckc, so only duckc's own
  // system can link it.
  const bool usesNet = options.target != duck::Target::Wasm64 && std::any_of(inputs.sources.begin(), inputs.sources.end(), [&](const duck::SourceFile &file) {
    return std::any_of(file.tokens.begin(), file.tokens.end(), [&](const duck::Token &t) {
      return !t.string && (t.text == duck::Tok::Net || t.text == duck::Tok::TcpListener || t.text == duck::Tok::TcpConnection ||
                           t.text == duck::Tok::UdpSocket || t.text == duck::Tok::UdpEndpoint || t.text == duck::Tok::NetReceiveSettings ||
                           t.text == duck::Tok::NetReceiveEvent || t.text == duck::Tok::NetIncoming) &&
             !inputs.containerNames.count(t.text);
    });
  });
  // Another system's programs link that system's build of the runtime.
  if (usesNet && options.target != duck::HostTarget && options.netRuntime.empty())
    throw std::runtime_error(std::string("Net for the ") + (options.target == duck::Target::Linux ? "linux" : "windows") +
                             " target needs --net-runtime: that system's Net library (duck build finds it beside duckc)");
#ifdef DUCK_NET_LIBRARY
  const bool needsNet = usesNet;
  if (needsNet) duck::addInterface(inputs, netInterface, "<standard Net>");
#endif
  // Crypto is a native runtime too, built the same way.
  const bool usesCrypto = std::any_of(inputs.sources.begin(), inputs.sources.end(), [&](const duck::SourceFile &file) {
    return std::any_of(file.tokens.begin(), file.tokens.end(), [&](const duck::Token &t) {
      // A program's own Crypto ("#{Crypto" when it has only a static block) is not the standard one.
      if (t.string) return false;
      const char *name = t.text == duck::Tok::Crypto ? "Crypto" : t.text == duck::Tok::CryptoHash ? "CryptoHash" : nullptr;
      return name && !inputs.containerNames.count(name) && !inputs.containerNames.count(std::string("#{") + name);
    });
  });
  if (usesCrypto && options.target == duck::Target::Wasm64)
    throw std::runtime_error("Crypto is not available for wasm64 yet: it needs the native Windows or Linux target");
  if (usesCrypto && options.target != duck::HostTarget && options.cryptoRuntime.empty())
    throw std::runtime_error(std::string("Crypto for the ") + (options.target == duck::Target::Linux ? "linux" : "windows") +
                             " target needs --crypto-runtime: that system's Crypto library (duck build finds it beside duckc)");
#ifdef DUCK_CRYPTO_LIBRARY
  const bool needsCrypto = usesCrypto;
  if (needsCrypto) duck::addInterface(inputs, cryptoInterface, "<standard Crypto>");
#else
  if (usesCrypto) throw std::runtime_error("this duckc was built without the Crypto runtime");
#endif
  // DB too: SQLite is built into it, and libpq is loaded when a program connects to Postgres.
  const bool usesDB = std::any_of(inputs.sources.begin(), inputs.sources.end(), [&](const duck::SourceFile &file) {
    return std::any_of(file.tokens.begin(), file.tokens.end(), [&](const duck::Token &t) {
      if (t.string) return false;
      const char *name = t.text == duck::Tok::DB             ? "DB"
                         : t.text == duck::Tok::DbConnection ? "DbConnection"
                         : t.text == duck::Tok::DbRows       ? "DbRows"
                         : t.text == duck::Tok::DbStatement  ? "DbStatement"
                         : t.text == duck::Tok::DbError      ? "DbError"
                                                             : nullptr;
      return name && !inputs.containerNames.count(name) && !inputs.containerNames.count(std::string("#{") + name);
    });
  });
  if (usesDB && options.target == duck::Target::Wasm64)
    throw std::runtime_error("DB is not available for wasm64: a browser reaches a database through its server");
  if (usesDB && options.target != duck::HostTarget && options.dbRuntime.empty())
    throw std::runtime_error(std::string("DB for the ") + (options.target == duck::Target::Linux ? "linux" : "windows") +
                             " target needs --db-runtime: that system's DB library (duck build finds it beside duckc)");
#ifdef DUCK_DB_LIBRARY
  const bool needsDB = usesDB;
  if (needsDB) duck::addInterface(inputs, dbInterface, "<standard DB>");
#else
  if (usesDB) throw std::runtime_error("this duckc was built without the DB runtime");
#endif
  // Http: WinHTTP on Windows; libcurl, loaded when the first request runs, on Linux.
  const bool usesHttp = std::any_of(inputs.sources.begin(), inputs.sources.end(), [&](const duck::SourceFile &file) {
    return std::any_of(file.tokens.begin(), file.tokens.end(), [&](const duck::Token &t) {
      if (t.string) return false;
      const char *name = t.text == duck::Tok::Http          ? "Http"
                         : t.text == duck::Tok::HttpRequest ? "HttpRequest"
                         : t.text == duck::Tok::HttpError   ? "HttpError"
                         : t.text == duck::Tok::HttpServer  ? "HttpServer"
                         : t.text == duck::Tok::HttpServerRequest ? "HttpServerRequest"
                                                            : nullptr;
      return name && !inputs.containerNames.count(name) && !inputs.containerNames.count(std::string("#{") + name);
    });
  });
  // In a browser Http runs over fetch: Http.dk built for wasm64, and
  // HttpFetch.js linked by duck build.
  const bool webHttp = usesHttp && options.target == duck::Target::Wasm64;
  if (webHttp) duck::addInterface(inputs, webHttpInterface, "<standard Http>");
  if (usesHttp && !webHttp && options.target != duck::HostTarget && options.httpRuntime.empty())
    throw std::runtime_error(std::string("Http for the ") + (options.target == duck::Target::Linux ? "linux" : "windows") +
                             " target needs --http-runtime: that system's Http library (duck build finds it beside duckc)");
#ifdef DUCK_HTTP_LIBRARY
  const bool needsHttp = usesHttp && !webHttp;
  if (needsHttp) duck::addInterface(inputs, httpInterface, "<standard Http>");
#else
  if (usesHttp && !webHttp) throw std::runtime_error("this duckc was built without the Http runtime");
#endif
  // Json: its parser and writer, which need only the C library.
  const bool usesJson = std::any_of(inputs.sources.begin(), inputs.sources.end(), [&](const duck::SourceFile &file) {
    return std::any_of(file.tokens.begin(), file.tokens.end(), [&](const duck::Token &t) {
      if (t.string) return false;
      const char *name = t.text == duck::Tok::Json           ? "Json"
                         : t.text == duck::Tok::JsonValue    ? "JsonValue"
                         : t.text == duck::Tok::JsonDocument ? "JsonDocument"
                         : t.text == duck::Tok::JsonWriter   ? "JsonWriter"
                         : t.text == duck::Tok::JsonKind     ? "JsonKind"
                                                             : nullptr;
      return name && !inputs.containerNames.count(name) && !inputs.containerNames.count(std::string("#{") + name);
    });
  });
  // In a browser duck build compiles Json's C side with emcc when it links.
  const bool webJson = usesJson && options.target == duck::Target::Wasm64;
  if (webJson) duck::addInterface(inputs, webJsonInterface, "<standard Json>");
  if (usesJson && !webJson && options.target != duck::HostTarget && options.jsonRuntime.empty())
    throw std::runtime_error(std::string("Json for the ") + (options.target == duck::Target::Linux ? "linux" : "windows") +
                             " target needs --json-runtime: that system's Json library (duck build finds it beside duckc)");
#ifdef DUCK_JSON_LIBRARY
  const bool needsJson = usesJson && !webJson;
  if (needsJson) duck::addInterface(inputs, jsonInterface, "<standard Json>");
#else
  if (usesJson && !webJson) throw std::runtime_error("this duckc was built without the Json runtime");
#endif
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

#ifdef DUCK_NET_LIBRARY
  if (needsNet) {
    const auto [library, hash] = runtimeLibrary("Net", options.netRuntime, DUCK_NET_LIBRARY, netRuntimeHash);
    ir += "\n; Duck Net runtime " + hash + "\n";
    if (options.target == duck::Target::Windows) {
      // COFF carries these dependencies through separately compiled Duck modules.
      duck::addLinkerOption(ir, "/DEFAULTLIB:\"" + library + "\"");
      duck::addLinkerOption(ir, "/DEFAULTLIB:Ws2_32.lib");
    } else {
      // ELF carries them as dependent libraries, which lld reads.
      duck::addDependentLibrary(ir, library);
      duck::addDependentLibrary(ir, "pthread");
    }
  }
#endif
#ifdef DUCK_CRYPTO_LIBRARY
  if (needsCrypto) {
    const auto [library, hash] = runtimeLibrary("Crypto", options.cryptoRuntime, DUCK_CRYPTO_LIBRARY, cryptoRuntimeHash);
    ir += "\n; Duck Crypto runtime " + hash + "\n";
    if (options.target == duck::Target::Windows) {
      duck::addLinkerOption(ir, "/DEFAULTLIB:\"" + library + "\"");
      duck::addLinkerOption(ir, "/DEFAULTLIB:Bcrypt.lib"); // BCryptGenRandom
    } else {
      duck::addDependentLibrary(ir, library);
    }
  }
#endif
#ifdef DUCK_DB_LIBRARY
  if (needsDB) {
    const auto [library, hash] = runtimeLibrary("DB", options.dbRuntime, DUCK_DB_LIBRARY, dbRuntimeHash);
    ir += "\n; Duck DB runtime " + hash + "\n";
    if (options.target == duck::Target::Windows) {
      duck::addLinkerOption(ir, "/DEFAULTLIB:\"" + library + "\"");
    } else {
      duck::addDependentLibrary(ir, library);
      duck::addDependentLibrary(ir, "m");       // SQLite's math functions
      duck::addDependentLibrary(ir, "dl");      // dlopen for libpq, before glibc 2.34
      duck::addDependentLibrary(ir, "pthread");
    }
  }
#endif
#ifdef DUCK_HTTP_LIBRARY
  if (needsHttp) {
    const auto [library, hash] = runtimeLibrary("Http", options.httpRuntime, DUCK_HTTP_LIBRARY, httpRuntimeHash);
    ir += "\n; Duck Http runtime " + hash + "\n";
    if (options.target == duck::Target::Windows) {
      duck::addLinkerOption(ir, "/DEFAULTLIB:\"" + library + "\"");
      duck::addLinkerOption(ir, "/DEFAULTLIB:Winhttp.lib");
      duck::addLinkerOption(ir, "/DEFAULTLIB:Crypt32.lib"); // checking a Trust file's certificates
      duck::addLinkerOption(ir, "/DEFAULTLIB:Ws2_32.lib");  // HttpServer's sockets
      duck::addLinkerOption(ir, "/DEFAULTLIB:Secur32.lib"); // and its TLS: SChannel
      duck::addLinkerOption(ir, "/DEFAULTLIB:Ncrypt.lib");
    } else {
      duck::addDependentLibrary(ir, library);
      duck::addDependentLibrary(ir, "dl");      // dlopen for libcurl, before glibc 2.34
      duck::addDependentLibrary(ir, "pthread");
    }
  }
#endif
#ifdef DUCK_JSON_LIBRARY
  if (needsJson) {
    const auto [library, hash] = runtimeLibrary("Json", options.jsonRuntime, DUCK_JSON_LIBRARY, jsonRuntimeHash);
    ir += "\n; Duck Json runtime " + hash + "\n";
    if (options.target == duck::Target::Windows) {
      duck::addLinkerOption(ir, "/DEFAULTLIB:\"" + library + "\"");
    } else {
      duck::addDependentLibrary(ir, library);
      duck::addDependentLibrary(ir, "m");
      duck::addDependentLibrary(ir, "pthread");
    }
  }
#endif
  // The first line names the browser libraries duck build links.
  if (webNet || webHttp || webJson)
    ir.insert(0, std::string("; Duck web:") + (webNet ? " WebTransport" : "") + (webHttp ? " Http" : "") +
                     (webJson ? " Json" : "") + "\n");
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
    std::optional<QueryFacts> queryFacts;
    duck::FrontendOptions loading;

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
    printErrors(e.errors, texts);
    return 1;
  } catch (const duck::CompileError &e) {
    printError(e, texts);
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
