#pragma once
// Loading source files: reading, lexing and parsing them on worker threads.
// duckc, the standard library's compiler and duckq all load through this.
#include "Pipeline.h"
#include <condition_variable>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>

namespace duck {
// One file to load: a source file, or an interface file given with --import.
struct InputFile {
  std::string path;
  bool import = false;
  bool dependency = false;
  SourceId source = 0; // Registered before the workers start; unused for an interface.
  std::shared_ptr<const Defines> defines; // For its #if; null for none. An interface is already preprocessed.
};

struct SourceFile {
  bool dependency;
  std::vector<Token> tokens;
  // Position among the inputs, then the part of an interface file. Workers
  // finish in any order; sorting on this restores the order of the inputs.
  std::pair<size_t, size_t> order{};
  // A part of an interface file read by a worker: its path, registered and
  // stamped onto the tokens once the workers stop.
  std::string unregistered;
  std::vector<Comment> comments; // When FrontendOptions::lexed asks for them.
  Branches branches;             // Of its #if, when tolerant.
};

struct ParsedSource {
  Program unit;
  std::vector<Token> interface; // What importers read, when writing an interface file.
  std::exception_ptr failure;
  // Of SourceFile::branches.others: those that parse, and why one does not.
  std::vector<Program> others;
  std::exception_ptr othersFailure;
};

struct Inputs {
  std::vector<SourceFile> sources;
  std::set<std::string> containerNames;
  MacroTable macros;
};

// File contents by the path given in the inputs, for diagnostics.
using SourceTexts = std::map<std::string, std::string>;

// Adds an interface file's text to the inputs: tokens already lexed and
// preprocessed, with the bodies importers never read left empty.
void addInterface(Inputs &inputs, const std::string &text, const std::string &path);

struct FrontendOptions {
  // For tools that read code which may not compile. A file that fails keeps
  // its failure and the others still load; each input is exactly one source,
  // in order, with no tokens when it could not be lexed. A byte order mark is
  // skipped. The code of every #if branch is loaded, also of those not taken.
  bool tolerant = false;
  // Only the first half of that: a file that fails keeps its failure and the
  // others still load, one source for each input, but as a compile reads them.
  bool keepGoing = false;
  bool names = false; // Fill Program::written of every source that is not a dependency.
  // Threads that read, lex and parse. Zero falls back to one.
  size_t workers = 4;
  // Called on the worker thread that read and lexed source file i, with its
  // text and comments. Not called for an interface, nor, unless tolerant, for
  // a file that failed. A thrown exception is reported as a file failure.
  std::function<void(size_t i, const SourceFile &source, const std::string &text)> lexed;
};

// Loads the inputs on a few worker threads in two rounds. In the first, each
// worker takes the next input, reads and lexes it, and adds its tokens to the
// second queue. Parsing needs every file's container names and macros, so the
// second round starts only once all files are lexed: then the same workers
// take lexed files from the second queue and parse them. Results keep the
// order of the inputs, so the output and the first reported error never
// depend on which worker finished first.
class Frontend {
public:
  Inputs inputs; // Its sources are the second queue.

  // outputPath is refused as an input; empty for none.
  Frontend(std::vector<InputFile> files, std::filesystem::path outputPath, FrontendOptions options = {});
  ~Frontend();
  Frontend(const Frontend &) = delete;
  Frontend &operator=(const Frontend &) = delete;

  // Waits for the first round, then collects names and macros in input order.
  // Diagnostics need the text of every file that was read.
  void lexAll(SourceTexts &sourceTexts);
  // The second round, over every source including ones added after lexing, or
  // only those set in wanted. A source gives up its tokens when it is parsed,
  // so a later call may only want others, unless keepTokens has them copied.
  std::vector<ParsedSource> parseAll(bool writeInterface, std::vector<char> wanted = {}, bool keepTokens = false);
  // Why input i could not be read or lexed, or null. Valid after lexAll.
  std::exception_ptr failure(size_t i) const { return failures[i]; }

private:
  std::vector<InputFile> files;
  std::filesystem::path outputPath;
  FrontendOptions options;
  std::vector<std::string> texts;           // By file, for diagnostics.
  std::vector<char> read;                   // By file: its text was read.
  std::vector<std::exception_ptr> failures; // By file, from the first round.
  std::vector<ParsedSource> results;        // By source, from the second round.
  std::vector<char> wanted;                 // By source: parse it. Empty for all.
  std::vector<std::thread> workers;
  std::mutex lock;
  std::condition_variable wake, settled;
  size_t nextFile = 0, lexedFiles = 0, nextSource = 0, parsedSources = 0;
  bool parsing = false, wantInterface = false, keepTokens = false, stopping = false;

  void stopWorkers();
  void work();
  std::vector<SourceFile> lex(size_t i, std::string &buffer);
  void parse(SourceFile &source, ParsedSource &result);
};
} // namespace duck
