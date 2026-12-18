#include "Frontend.h"
#include <algorithm>
#include <fstream>

namespace duck {
namespace fs = std::filesystem;

namespace {
// A guess at a source file's length. Each worker reserves it once and reuses
// the buffer, so most files are read without growing it.
constexpr size_t ExpectedFileSize = 10000;

// Reads the whole stream into buffer, reusing its capacity from earlier files.
void readAll(std::ifstream &input, std::string &buffer) {
  buffer.clear();
  char chunk[16384];

  while (input.read(chunk, sizeof chunk), input.gcount() > 0) buffer.append(chunk, size_t(input.gcount()));
}

void readSource(std::string &buffer, const std::string &path, const fs::path &outputPath) {
  if (path == "-o") throw std::runtime_error("-o must occur once, after all input files");

  std::ifstream input(path, std::ios::binary);

  if (!input) throw std::runtime_error(path + ": cannot open input file");

  std::error_code error;

  if (!outputPath.empty() && fs::equivalent(fs::path(path), outputPath, error))
    throw std::runtime_error(path + ": output must not overwrite an input file");

  readAll(input, buffer);

  if (input.bad()) throw std::runtime_error(path + ": cannot read input file");
}

// A dependency's statements are private to the module defining them, and its
// tests belong to its own test build.
void stripDependencyBody(Program &unit) {
  unit.erase(std::remove_if(unit.begin(), unit.end(), [](const Function &f) { return f.script; }), unit.end());
  unit.tests.clear();
}
} // namespace

void addInterface(Inputs &inputs, const std::string &text, const std::string &path) {
  std::string key;

  for (auto &file : readInterface(text, path, key)) {
    stampSource(file.tokens, registerSource(file.source));
    collectNamesAndMacros(file.tokens, inputs.containerNames, inputs.macros);
    inputs.sources.push_back({true, std::move(file.tokens), {}, {}, {}, {}});
  }
}

Frontend::Frontend(std::vector<InputFile> inputFiles, fs::path outputPath, FrontendOptions options)
    : files(std::move(inputFiles)), outputPath(std::move(outputPath)), options(std::move(options)), texts(files.size()),
      read(files.size()), failures(files.size()) {
  // Register the source paths in input order, so a file gets the same index
  // on every run, then freeze the table for the workers to read.
  for (auto &file : files)
    if (!file.import) file.source = registerSource(file.path);

  // Even an empty input list may get interfaces before parseAll. Always
  // leave a worker to service it, including when a CPU count returned zero.
  const auto count = std::max<size_t>(1, std::min(this->options.workers, files.size()));
  workers.reserve(count);
  inputs.sources.reserve(files.size());
  freezeSources(true);

  try {
    for (size_t i = 0; i < count; ++i) workers.emplace_back([this] { work(); });
  } catch (...) {
    // The destructor won't run for a failed constructor. Don't destroy a
    // joinable thread or leave the global source table frozen.
    stopWorkers();
    throw;
  }
}

Frontend::~Frontend() { stopWorkers(); }

void Frontend::stopWorkers() {
  {
    std::lock_guard<std::mutex> guard(lock);
    stopping = true;
  }

  wake.notify_all();

  for (auto &worker : workers) worker.join();

  freezeSources(false);
}

void Frontend::lexAll(SourceTexts &sourceTexts) {
  {
    std::unique_lock<std::mutex> guard(lock);
    settled.wait(guard, [&] { return lexedFiles == files.size(); });
  }

  // The workers are idle, so the table may grow again.
  freezeSources(false);
  std::stable_sort(inputs.sources.begin(), inputs.sources.end(),
                   [](const SourceFile &a, const SourceFile &b) { return a.order < b.order; });

  for (auto &source : inputs.sources)
    if (!source.unregistered.empty()) {
      stampSource(source.tokens, registerSource(source.unregistered));
      source.unregistered.clear();
    }

  for (size_t i = 0; i < files.size(); ++i)
    if (!files[i].import && read[i]) sourceTexts[files[i].path] = std::move(texts[i]);

  if (options.tolerant || options.keepGoing) {
    for (const auto &source : inputs.sources) {
      const auto i = source.order.first;
      if (failures[i]) continue;

      try {
        collectContainerNames(source.tokens, inputs.containerNames);
        collectMacros(source.tokens, inputs.macros);

        for (const auto &other : source.branches.others) collectContainerNames(other, inputs.containerNames);
      } catch (...) {
        failures[i] = std::current_exception();
      }
    }

    return;
  }

  for (size_t i = 0; i < files.size(); ++i)
    if (failures[i]) std::rethrow_exception(failures[i]);

  for (const auto &source : inputs.sources)
    collectNamesAndMacros(source.tokens, inputs.containerNames, inputs.macros);
}

std::vector<ParsedSource> Frontend::parseAll(bool writeInterface, std::vector<char> only, bool keep) {
  {
    std::lock_guard<std::mutex> guard(lock);
    if (!only.empty() && only.size() != inputs.sources.size())
      throw std::invalid_argument("source selection must have one entry per source");

    results.clear();
    results.resize(inputs.sources.size());
    nextSource = parsedSources = 0;
    wantInterface = writeInterface;
    keepTokens = keep;
    wanted = std::move(only);
    parsing = true;
    freezeSources(true);
  }

  wake.notify_all();
  std::unique_lock<std::mutex> guard(lock);
  settled.wait(guard, [&] { return parsedSources == inputs.sources.size(); });
  parsing = false;
  freezeSources(false);
  return std::move(results);
}

void Frontend::work() {
  std::string buffer;
  buffer.reserve(ExpectedFileSize);
  std::unique_lock<std::mutex> guard(lock);

  for (;;) {
    wake.wait(guard, [&] {
      return stopping || nextFile < files.size() || (parsing && nextSource < inputs.sources.size());
    });

    if (stopping) return;

    if (nextFile < files.size()) {
      const auto i = nextFile++;
      guard.unlock();
      auto lexed = lex(i, buffer);
      guard.lock();

      for (auto &source : lexed) inputs.sources.push_back(std::move(source));

      if (++lexedFiles == files.size()) settled.notify_all();
    } else {
      const auto i = nextSource++;

      if (wanted.empty() || wanted[i]) {
        guard.unlock();
        parse(inputs.sources[i], results[i]);
        guard.lock();
      }

      if (++parsedSources == inputs.sources.size()) settled.notify_all();
    }
  }
}

std::vector<SourceFile> Frontend::lex(size_t i, std::string &buffer) {
  const auto &file = files[i];
  const Defines empty;
  const Defines &defines = file.defines ? *file.defines : empty;
  std::vector<SourceFile> lexed;

  if (options.tolerant) {
    SourceFile source{file.dependency, {}, {i, 0}, {}, {}, {}};

    try {
      readSource(buffer, file.path, outputPath);

      if (buffer.compare(0, 3, "\xEF\xBB\xBF") == 0) buffer.erase(0, 3);

      texts[i] = buffer;
      read[i] = true;
      source.tokens = preprocess(duck::lex(buffer, file.source, options.lexed ? &source.comments : nullptr), defines,
                                 source.branches);
    } catch (...) {
      failures[i] = std::current_exception();
    }

    // A tolerant indexer may itself encounter malformed syntax while
    // collecting declarations. Report that file's error on the caller.
    if (options.lexed) {
      try {
        options.lexed(i, source, texts[i]);
      } catch (...) {
        if (!failures[i]) failures[i] = std::current_exception();
        source.tokens.clear();
      }
    }

    lexed.push_back(std::move(source));
    return lexed;
  }

  try {
    if (file.import) {
      std::ifstream input(file.path, std::ios::binary);

      if (!input) throw std::runtime_error(file.path + ": cannot open interface file");

      readAll(input, buffer);
      if (input.bad()) throw std::runtime_error(file.path + ": cannot read interface file");
      std::string key;
      size_t index = 0;

      for (auto &part : readInterface(buffer, file.path, key))
        lexed.push_back({true, std::move(part.tokens), {i, index++}, std::move(part.source), {}, {}});
    } else {
      readSource(buffer, file.path, outputPath);
      texts[i] = buffer;
      read[i] = true;
      SourceFile source{file.dependency, {}, {i, 0}, {}, {}, {}};
      source.tokens = preprocess(duck::lex(buffer, file.source, options.lexed ? &source.comments : nullptr), defines);

      if (options.lexed) options.lexed(i, source, texts[i]);

      lexed.push_back(std::move(source));
    }
  } catch (...) {
    failures[i] = std::current_exception();
    lexed.clear();

    if (options.keepGoing) lexed.push_back({file.dependency, {}, {i, 0}, {}, {}, {}});
  }

  return lexed;
}

// The interface is made from the tokens the parser sees, before parsing
// consumes them, and the parse that tells which bodies importers read.
void Frontend::parse(SourceFile &source, ParsedSource &result) {
  if (source.tokens.empty()) return; // It failed to lex, which is reported there.

  try {
    if (!source.dependency && wantInterface) {
      result.unit = parseKeeping(source.tokens, inputs.containerNames, inputs.macros, options.names);
      result.interface = interfaceTokens(std::move(source.tokens), result.unit);
    } else if (options.names) {
      result.unit = parseKeeping(source.tokens, inputs.containerNames, inputs.macros, true);

      if (source.dependency) stripDependencyBody(result.unit);
    } else {
      // A copy, not parseKeeping: a failed parse must keep its tokens too.
      result.unit = keepTokens ? duck::parse(source.tokens, inputs.containerNames, inputs.macros)
                               : duck::parse(std::move(source.tokens), inputs.containerNames, inputs.macros);

      if (source.dependency) stripDependencyBody(result.unit);
    }
  } catch (...) {
    result.failure = std::current_exception();
  }

  for (auto &other : source.branches.others) {
    try {
      result.others.push_back(keepTokens ? duck::parse(other, inputs.containerNames, inputs.macros)
                                         : duck::parse(std::move(other), inputs.containerNames, inputs.macros));
    } catch (...) {
      if (!result.othersFailure) result.othersFailure = std::current_exception();
    }
  }
}
} // namespace duck
