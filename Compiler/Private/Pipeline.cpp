#include "Pipeline.h"
#include "Timing.h"
#include "Workers.h"
#include <atomic>
#include <exception>
#include <algorithm>
#include <string_view>
#include <unordered_map>

namespace duck {
// Codegen.cpp emits these only after the module's uses are known.
std::string emitReferencedDefaults(const Symbols &symbols, const std::string &module);

Program combineUnits(std::vector<Program> units) {
  Program program;
  size_t size = 0, scripts = 0;

  for (const auto &unit : units)
    size += unit.size();

  program.reserve(size);

  for (auto &unit : units) {
    for (auto &record : unit.records) program.records.push_back(std::move(record));
    for (auto &fragment : unit.enums) program.enums.push_back(std::move(fragment));
    for (auto &field : unit.statics) program.statics.push_back(std::move(field));
    for (auto &source : unit.sources) program.sources.push_back(std::move(source));
    for (auto &test : unit.tests) program.tests.push_back(std::move(test));
    for (auto &host : unit.markupHosts) program.markupHosts.push_back(std::move(host));
    for (auto &value : unit.markupValues) program.markupValues.push_back(std::move(value));
    for (auto &name : unit.written) program.written.push_back(std::move(name));
    program.joined = program.joined || unit.joined;

    for (auto &function : unit) {
      if (function.script) function.name.text = "$exec." + std::to_string(scripts++);

      program.push_back(std::move(function));
    }
  }

  return program;
}
void enableTests(Program &program) {
  std::map<std::string, Token> seen;

  for (auto &test : program.tests) {
    const auto [existing, added] = seen.emplace(test.testName, test.name);

    if (!added) fail(test.name, "test '" + test.testName + "' is already declared at " + where(existing->second));

    program.push_back(std::move(test));
  }

  program.tests.clear();
}
// Destroying a container with a file field closes the file, so the module
// needs the file runtime even when no function touches a file directly.
static bool fileFields(const Symbols &symbols) {
  for (const auto &[name, record] : symbols.records)
    for (const auto &field : record.fields)
      if (fileValue(field.type)) return true;

  return false;
}
// Likewise, destroying a container with a task field stops and waits for it.
static bool taskFields(const Symbols &symbols) {
  for (const auto &[name, record] : symbols.records)
    for (const auto &field : record.fields)
      if (taskValue(field.type) || channelValue(field.type)) return true;

  return false;
}
// Print and PrintErr. Print writes each line under the C library's lock on
// stdout and flushes it when stdout is not a terminal (a pipe, a file, a
// service manager), so lines are whole and arrive at once. A terminal keeps
// the faster buffered output. PrintErr writes its line in one unbuffered
// write to stderr (descriptor 2).
static std::string printRuntimeIR(const std::set<std::string> &nativeSymbols, Target target) {
  // Linux and emscripten share the POSIX names; only Windows differs.
  const bool wasm = target != Target::Windows;
  const std::string lock = wasm ? "flockfile" : "_lock_file", unlock = wasm ? "funlockfile" : "_unlock_file";
  const std::string isatty = wasm ? "isatty" : "_isatty", write = wasm ? "write" : "_write";
  const std::string size = wasm ? "i64" : "i32";
  std::string ir;
  auto declare = [&](const std::string &symbol, const std::string &declaration) {
    if (!nativeSymbols.count(symbol)) ir += declaration + "\n";
  };

  if (wasm) declare("stdout", "@stdout = external global ptr");
  else declare("__acrt_iob_func", "declare ptr @__acrt_iob_func(i32)");

  declare(lock, "declare void @" + lock + "(ptr)");
  declare(unlock, "declare void @" + unlock + "(ptr)");
  declare(isatty, "declare i32 @" + isatty + "(i32)");
  declare(write, "declare " + size + " @" + write + "(i32, ptr, " + size + ")");
  ir += "@duck.print.piped = internal global i8 -1\n";
  ir += "define internal ptr @duck.print.stdout() {\nentry:\n";
  ir += wasm ? "  %f = load ptr, ptr @stdout\n" : "  %f = call ptr @__acrt_iob_func(i32 1)\n";
  ir += "  ret ptr %f\n}\n";
  ir += "define internal void @duck.print.begin() {\nentry:\n  %f = call ptr @duck.print.stdout()\n"
        "  call void @" + lock + "(ptr %f)\n  ret void\n}\n";
  ir += R"IR(define internal void @duck.print.end() {
entry:
  %f = call ptr @duck.print.stdout()
  %known = load i8, ptr @duck.print.piped
  %unknown = icmp eq i8 %known, -1
  br i1 %unknown, label %probe, label %decide
probe:
  %terminal = call i32 @)IR" + isatty + R"IR((i32 1)
  %isPipe = icmp eq i32 %terminal, 0
  %piped8 = zext i1 %isPipe to i8
  store i8 %piped8, ptr @duck.print.piped
  br label %decide
decide:
  %state = load i8, ptr @duck.print.piped
  %flush = icmp eq i8 %state, 1
  br i1 %flush, label %flushing, label %done
flushing:
  %ignored = call i32 @fflush(ptr %f)
  br label %done
done:
  call void @)IR" + unlock + R"IR((ptr %f)
  ret void
}
; %text is a name: {i64 references, i64 length, bytes}. One write of the
; bytes and the newline, so lines from threads stay whole; a line beyond the
; 4 KiB buffer is written in two parts.
define internal void @duck.print.error(ptr %text) {
entry:
  %buffer = alloca [4096 x i8]
  %lengthAt = getelementptr i8, ptr %text, i64 8
  %length = load i64, ptr %lengthAt
  %data = getelementptr i8, ptr %text, i64 16
  %fits = icmp ult i64 %length, 4096
  br i1 %fits, label %whole, label %parts
whole:
  call void @llvm.memmove.p0.p0.i64(ptr %buffer, ptr %data, i64 %length, i1 false)
  %newlineAt = getelementptr i8, ptr %buffer, i64 %length
  store i8 10, ptr %newlineAt
  %total = add i64 %length, 1
)IR";
  const auto count = [&](const std::string &value, const std::string &name) {
    return wasm ? "" : "  %" + name + " = trunc i64 " + value + " to i32\n";
  };
  const auto arg = [&](const std::string &value, const std::string &name) { return wasm ? value : "%" + name; };
  ir += count("%total", "total32");
  ir += "  %w1 = call " + size + " @" + write + "(i32 2, ptr %buffer, " + size + " " + arg("%total", "total32") + ")\n";
  ir += "  ret void\nparts:\n";
  ir += count("%length", "length32");
  ir += "  %w2 = call " + size + " @" + write + "(i32 2, ptr %data, " + size + " " + arg("%length", "length32") + ")\n";
  ir += "  store i8 10, ptr %buffer\n";
  ir += "  %w3 = call " + size + " @" + write + "(i32 2, ptr %buffer, " + size + " 1)\n";
  ir += "  ret void\n}\n";
  return ir;
}

// Appends what assembleModule returns to `module`. The function bodies are
// most of a module, often tens of megabytes, so the string grows once to
// hold them and is never copied whole.
// The list of statics to destroy at a normal exit, shared by every module
// through comdats: `{ fini, next }` nodes, pushed as each static finishes
// initializing and run newest first, so in reverse initialization order.
static std::string staticExitIR() {
  return "$duck$fini.list = comdat any\n@duck$fini.list = linkonce_odr global ptr null, comdat\n"
         "$duck$fini.hooked = comdat any\n@duck$fini.hooked = linkonce_odr global i1 false, comdat\n"
         "$duck$fini.push = comdat any\n"
         "define linkonce_odr void @duck$fini.push(ptr %node) comdat {\nentry:\n"
         "  %head = load ptr, ptr @duck$fini.list\n"
         "  %next = getelementptr { ptr, ptr }, ptr %node, i32 0, i32 1\n"
         "  store ptr %head, ptr %next\n  store ptr %node, ptr @duck$fini.list\n  ret void\n}\n"
         "$duck$fini.run = comdat any\n"
         "define linkonce_odr void @duck$fini.run() comdat {\nentry:\n  br label %loop\nloop:\n"
         "  %node = load ptr, ptr @duck$fini.list\n  %done = icmp eq ptr %node, null\n"
         "  br i1 %done, label %exit, label %step\nstep:\n"
         "  %link = getelementptr { ptr, ptr }, ptr %node, i32 0, i32 1\n  %next = load ptr, ptr %link\n"
         "  store ptr %next, ptr @duck$fini.list\n  %fini = load ptr, ptr %node\n  call void %fini()\n"
         "  br label %loop\nexit:\n  ret void\n}\n"
         "$duck$fini.hook = comdat any\n"
         "define linkonce_odr void @duck$fini.hook() comdat {\nentry:\n"
         "  %hooked = load i1, ptr @duck$fini.hooked\n  br i1 %hooked, label %exit, label %install\n"
         "install:\n  store i1 true, ptr @duck$fini.hooked\n  %status = call i32 @atexit(ptr @duck$fini.run)\n"
         "  br label %exit\nexit:\n  ret void\n}\n";
}
static void assembleModuleInto(std::string &module, const std::vector<FunctionIR> &functions, bool entry,
                               const std::set<std::string> &nativeSymbols, bool mainArguments, bool fileFields,
                               Target target, bool taskFields) {
  module +=
      "; Duck bootstrap LLVM IR\ndeclare i32 @printf(ptr, ...)\n"
      "declare double @llvm.floor.f64(double)\ndeclare void @llvm.trap()\n"
      "declare void @llvm.memset.p0.i64(ptr, i8, i64, i1)\n"
      "declare void @llvm.memmove.p0.p0.i64(ptr, ptr, i64, i1)\n";
  if (!nativeSymbols.count("fflush")) module += "declare i32 @fflush(ptr)\n";
  module += printRuntimeIR(nativeSymbols, target);

  // All entry points register slot zero, even when only an imported module
  // uses the scheduler. Native-created threads keep their null TLS slot.
  module += R"IR(%duck.thread.slot = type { i32, ptr, ptr, ptr }
$duck$thread.main = comdat any
$duck$thread.self = comdat any
@duck$thread.main = linkonce_odr global %duck.thread.slot { i32 1, ptr null, ptr null, ptr null }, comdat
@duck$thread.self = linkonce_odr thread_local global ptr null, comdat
)IR";
  bool needsText = false, needsBig = false, needsDecimal = false, needsCollections = mainArguments;
  bool needsPairs = false;
  bool needsFunc = false, needsMeta = false, needsMarkup = false, needsScope = false;
  std::map<std::string, std::string> mathImports;

  for (const auto &f : functions) mathImports.insert(f.mathImports.begin(), f.mathImports.end());

  // The floor intrinsic is declared above, and a program may import a C math
  // function itself.
  for (const auto &[symbol, declaration] : mathImports)
    if (symbol != "llvm.floor.f64" && !nativeSymbols.count(symbol)) module += declaration;

  for (const auto &f : functions) needsScope = needsScope || f.usesScopeRuntime;

  bool needsFile = fileFields;

  for (const auto &f : functions) needsFile = needsFile || f.usesFileRuntime;

  for (const auto &f : functions) {
    needsMarkup = needsMarkup || f.usesMarkupRuntime;
    needsFunc = needsFunc || f.usesFuncRuntime;
    needsMeta = needsMeta || f.usesMetaRuntime;
  }

  needsCollections = needsCollections || needsMarkup || needsFile; // file.List gives a string [].

  for (const auto &f : functions) {
    needsBig = needsBig || f.usesBigRuntime;
    needsDecimal = needsDecimal || f.usesDecimalRuntime;
    needsPairs = needsPairs || f.usesPairRuntime;
    needsCollections = needsCollections || f.usesCollectionRuntime || needsPairs;
  }

  // big storage shares the text reference count and the wide digit printer;
  // collections release text and big elements through it.
  for (const auto &f : functions) needsText = needsText || f.usesTextRuntime || needsBig || needsCollections || needsFile;

  bool needsHeap = needsMarkup;

  for (const auto &f : functions) needsHeap = needsHeap || f.usesHeapRuntime;
  const bool needsTasks =
      taskFields || std::any_of(functions.begin(), functions.end(), [](const auto &f) { return f.usesTaskRuntime; });
  const bool needsLocks = std::any_of(functions.begin(), functions.end(), [](const auto &f) { return f.usesLockRuntime; });
  // The runtimes and the thread layer share one declaration of each.
  auto runtimeSymbols = nativeSymbols;

  if (needsText || needsHeap || needsFunc || needsScope || needsTasks || needsLocks) {
    if (!nativeSymbols.count("malloc")) module += "declare ptr @malloc(i64)\n";
    if (!nativeSymbols.count("free")) module += "declare void @free(ptr)\n";
    runtimeSymbols.insert("malloc");
    runtimeSymbols.insert("free");
  }

  // Scopes and tasks both register exit handlers: declare atexit once for both.

  if ((needsScope || (needsTasks && target != Target::Wasm64)) && !runtimeSymbols.count("atexit")) {
    module += "declare i32 @atexit(ptr)\n";
    runtimeSymbols.insert("atexit");
  }

  if (needsScope) {
    module += scopeRuntimeIR(runtimeSymbols);
    std::set<std::string> names;

    for (const auto &f : functions) names.insert(f.scopeNames.begin(), f.scopeNames.end());

    for (const auto &name : names) module += "$duck$scope." + name + " = comdat any\n@duck$scope." + name +
                                          " = linkonce_odr global %duck.scope zeroinitializer, comdat\n";
  }

  if (needsFunc) module += funcRuntimeIR();
  if (needsMeta) module += metaRuntimeIR();
  if (needsHeap) module += heapRuntimeIR();

  if (target == Target::Wasm64) {
    // One executing thread. The sequential lowering still validates branches
    // and preserves their join points. Slot zero is always running.
    if (needsTasks) module += R"IR(
define internal i32 @duck.thread$count(i32 %mode) { ret i32 1 }
define internal i32 @duck.thread$status(i32 %index) {
  %valid = icmp eq i32 %index, 0
  br i1 %valid, label %running, label %invalid
running:
  ret i32 1
invalid:
  call void @llvm.trap()
  unreachable
}
)IR";
    if (needsLocks) module += R"IR(
define internal i64 @duck.lock$bit(ptr %address) { ret i64 0 }
define internal i32 @duck.lock$enter(i64 %mask, i1 %exclusive) { ret i32 0 }
define internal void @duck.lock$exit(i32 %token) { ret void }
)IR";
    for (const auto &f : functions)
      if (f.definition.find("@duck.detached$") != std::string::npos)
        throw std::runtime_error("tasks started with P{ } are unavailable on the wasm64 target");
  } else {
    if (needsTasks || needsLocks) {
      module += lockRuntimeIR(runtimeSymbols, target);
      runtimeSymbols.insert("Sleep"); // The Windows thread layer declares it; Sleep(seconds) shares it.
    }
    if (needsTasks) {
      module += taskRuntimeIR(runtimeSymbols);
      // Declared there; later runtimes (the environment reader on Linux) reuse them.
      runtimeSymbols.insert({"getenv", "atoi", "atexit"});
    }
  }
  if (needsText) module += textRuntimeIR();
  if (needsFile) module += fileRuntimeIR(runtimeSymbols, target);
  if (needsCollections) module += collectionRuntimeIR();
  if (needsPairs) module += pairRuntimeIR();
  if (needsMarkup) module += markupRuntimeIR();
  if (needsPairs && needsBig) module += collectionBigKeyIR();

  bool needsCalendar = false;

  for (const auto &f : functions) needsCalendar = needsCalendar || f.usesCalendarRuntime;
  if (needsCalendar) module += calendarRuntimeIR(runtimeSymbols, target, needsText);

  bool needsWide = needsBig;

  for (const auto &f : functions) needsWide = needsWide || f.usesWideRuntime;
  if (needsWide) module += wideRuntimeIR();
  if (needsBig) module += bigRuntimeIR();
  if (needsDecimal) module += decimalRuntimeIR();

  // Room for every function, plus the entry point and what the caller adds
  // after the module (a test runner) or before it (native math types).
  size_t bodies = 0;

  for (const auto &f : functions) bodies += f.globals.size() + f.definition.size();

  module.reserve(module.size() + bodies + 64 * 1024);

  for (const auto &f : functions)
    module += f.globals;

  module += '\n';

  for (const auto &f : functions)
    module += f.definition;

  if (!entry) return;

  if (mainArguments) {
    module += entryArgumentsIR(target);
    return;
  }

  module += "define i32 ";
  module += target == Target::Wasm64 ? "@__main_argc_argv(i32 %argc, ptr %argv)" : "@main()";
  module += " {\nentry:\n  store ptr @duck$thread.main, ptr @duck$thread.self\n  call void @duck.Main()\n  ret i32 0\n}\n";
}
std::string assembleModule(const std::vector<FunctionIR> &functions,
                           bool entry, const std::set<std::string> &nativeSymbols,
                           bool mainArguments, bool fileFields, Target target, bool taskFields) {
  std::string module;
  assembleModuleInto(module, functions, entry, nativeSymbols, mainArguments, fileFields, target, taskFields);
  return module;
}
void addDependentLibrary(std::string &module, const std::string &library) {
  static const std::string node = "!llvm.dependent-libraries = !{";
  std::string escaped;

  for (const char c : library) {
    if (c == '"' || c == '\\') {
      static const char digits[] = "0123456789ABCDEF";
      escaped += '\\';
      escaped += digits[(c >> 4) & 15];
      escaped += digits[c & 15];
    } else escaped += c;
  }

  // LLVM reads one such node per module, so later libraries join it. Their
  // numbers start far above anything else in the module.
  const auto at = module.find(node);
  const auto close = at == std::string::npos ? at : module.find('}', at);
  const size_t count = at == std::string::npos ? 0 : 1 + std::count(module.begin() + at, module.begin() + close, ',');
  const auto number = "!" + std::to_string(1000000 + count);

  if (at == std::string::npos) module += node + number + "}\n";
  else module.insert(close, ", " + number);

  module += number + " = !{!\"" + escaped + "\"}\n";
}

void addLinkerOption(std::string &module, const std::string &option) {
  static const std::string node = "!llvm.linker.options = !{";
  std::string escaped;

  for (const char c : option) {
    if (c == '"' || c == '\\') {
      static const char digits[] = "0123456789ABCDEF";
      escaped += '\\';
      escaped += digits[(c >> 4) & 15];
      escaped += digits[c & 15];
    } else escaped += c;
  }

  // As with dependent libraries: one node, numbered far above the module's own.
  const auto at = module.find(node);
  const auto close = at == std::string::npos ? at : module.find('}', at);
  const size_t count = at == std::string::npos ? 0 : 1 + std::count(module.begin() + at, module.begin() + close, ',');
  const auto number = "!" + std::to_string(2000000 + count);

  if (at == std::string::npos) module += node + number + "}\n";
  else module.insert(close, ", " + number);

  module += number + " = !{!\"" + escaped + "\"}\n";
}
static std::atomic<bool> keepStateUntilExit{false};
void keepCompileStateUntilExit(bool keep) { keepStateUntilExit = keep; }
static bool freeStatics = true;
void freeStaticsAtExit(bool free) { freeStatics = free; }
std::string compile(const Program &program, bool parallel) {
  return compileModule(program, {}, true, parallel);
}
static void rejectImportedEnumExtensions(const Program &program, const Program &imports) {
  for (const auto &fragment : program.enums)
    for (const auto &imported : imports.enums)
      if (fragment.name.text == imported.name.text)
        fail(fragment.name, "cannot extend imported enum '" + fragment.name.text +
                                "'; add members in its defining module");
}
static void mergeImportedSymbols(Symbols &symbols, const Symbols &imported, const Program &program, const Program &imports) {
  for (auto [name, record] : imported.records)
    if (record.imported = true; !symbols.records.emplace(name, record).second)
      for (const auto &fragment : program.records)
        if (fragment.name.text == name)
          fail(fragment.name, "cannot extend imported container '" + name +
                                  "'; add instance members in its defining module");

  for (const auto &f : imports) {
    if (f.name.text == Tok::Main)
      fail(f.name, "cannot import an executable module");

    if (!symbols.emplace(f.name.text, imported.at(f.name.text)).second)
      fail(f.name, "duplicate imported function '" + f.name.text + "'");
  }

  for (const auto &[name, info] : imported.enums)
    if (symbols.records.count(name) || !symbols.enums.emplace(name, info).second)
      fail(info.declaration, "duplicate type name '" + name + "'");

  for (auto [name, info] : imported.statics) {
    info.imported = true;

    if (symbols.count(name) || !symbols.statics.emplace(name, info).second)
      fail(info.declaration, "duplicate static field '" + name + "'");
  }
}
static void rejectImportedMarkupStorage(const Symbols &symbols, const Program &program) {
  for (const auto &host : program.markupHosts) {
    const auto found = symbols.records.find(host.text);

    if (found == symbols.records.end() || !found->second.imported) continue;

    if (!hasField(found->second, "$children"))
      fail(host, "'" + host.text + "' is defined in another module and cannot hold children; give it a this{ } block there");
  }

  for (const auto &value : program.markupValues) {
    const auto found = symbols.records.find(value.tag.text);

    if (found == symbols.records.end() || !found->second.imported) continue;

    if (!hasField(found->second, "value"))
      fail(value.tag, "'" + value.tag.text + "' is defined in another module; declare its value field there");
  }
}
static void validateImportedSignatures(const Symbols &symbols, const Symbols &imported) {
  for (const auto &[name, signature] : imported) {
    symbols.validateType(signature.result, signature.declaration);

    for (const auto &parameter : signature.parameters)
      symbols.validateType(parameter.type, parameter.name);
  }
}
static void validateScopedStorage(const Symbols &symbols) {
  auto validateScoped = [&](const Type &type, const Token &at) {
    symbols.validateType(type, at);

    if (type == Type::Void || funcValue(type) || (recordValue(type) && symbols.runtimeDefaults(type.record)) ||
        (fixedArray(type) && symbols.needsCleanup(type)))
      fail(at, typeName(type) + " cannot live in a named scope; its default must be a constant value");
  };

  for (const auto &[name, record] : symbols.records) {
    (void)name;

    for (const auto &field : record.fields)
      if (!field.scope.empty()) validateScoped(field.scopedType, field.name);
  }

  for (const auto &[name, info] : symbols.statics) {
    (void)name;

    if (!info.scope.empty()) validateScoped(info.scopedType, info.declaration);
  }
}
static void markUnwinders(std::vector<FunctionAnalysis> &analyses, const std::vector<const Function *> &evaluatedFunctions, const Program &imports) {
  // Which calls can come back because a callee ran @end: those reaching an
  // @end here, any call into another module, and calls through values, whose
  // targets are unknown. A module with neither @end nor imports has none.
  bool ends = !imports.empty();

  for (const auto &analysis : analyses) ends = ends || analysis.endsScope;

  if (ends) {
    std::set<std::string> importedFunctions;

    for (const auto &f : imports)
      if (f.nativeSymbol.empty()) importedFunctions.insert(f.name.text);

    auto unwinders = std::make_shared<std::set<std::string>>(importedFunctions);

    for (size_t i = 0; i < analyses.size(); ++i)
      if (analyses[i].endsScope || !analyses[i].indirectCalls.empty() || !analyses[i].duckCalls.empty())
        unwinders->insert(evaluatedFunctions[i]->name.text);

    // Visit each edge at most once, even when a long call chain is written
    // caller first. Views refer to stable call targets and set entries.
    std::unordered_map<std::string_view, std::vector<size_t>> callers;
    for (size_t i = 0; i < analyses.size(); ++i)
      if (!unwinders->count(evaluatedFunctions[i]->name.text))
        for (const auto &[call, target] : analyses[i].callTargets)
          callers[target].push_back(i);

    std::vector<std::string_view> work(unwinders->begin(), unwinders->end());
    while (!work.empty()) {
      const auto found = callers.find(work.back());
      work.pop_back();
      if (found == callers.end()) continue;
      for (auto i : found->second) {
        const auto [name, added] = unwinders->insert(evaluatedFunctions[i]->name.text);
        if (added) work.push_back(*name);
      }
    }

    for (auto &analysis : analyses) {
      analysis.unwinders = unwinders;
      analysis.unwindIndirect = true;
    }
  }
}
static void rejectUnusedScripts(const Program &program, const std::vector<FunctionAnalysis> &analyses) {
  if (std::none_of(program.begin(), program.end(), [](const Function &f) { return f.script; })) return;
  std::set<std::string> executed;

  for (const auto &analysis : analyses)
    for (const auto &[call, target] : analysis.callTargets) {
      (void)call;
      executed.insert(target);
    }

  for (const auto &function : program)
    if (function.script && !executed.count(function.name.text))
      fail(function.name, "file-scope statement never runs: no Exec in this module targets this "
                          "file; call Exec on the file, or move the statement into a function");
}
static void markFieldRuntimes(const Symbols &symbols, std::vector<FunctionIR> &fragments) {
  for (const auto &[name, record] : symbols.records)
    for (const auto &field : record.fields) {
      Type leaf = field.type;

      while (arrayValue(leaf)) leaf = *leaf.element;
      if (leaf.base == Type::Pair && !fragments.empty()) fragments.front().usesPairRuntime = true;
      if (funcValue(leaf) && !fragments.empty()) fragments.front().usesFuncRuntime = true;
      if (markupValue(field.type) && !fragments.empty()) fragments.front().usesMarkupRuntime = true;

      if ((leaf.role != Type::Raw || field.type.role != Type::Raw) && !fragments.empty())
        fragments.front().usesHeapRuntime = true;

      if (collectionValue(leaf) && trackedAlias(*leaf.element) && !fragments.empty())
        fragments.front().usesHeapRuntime = true;
    }
}
static void closeCleanupSets(const Symbols &symbols, std::set<std::string> &cleanups, std::set<std::string> &destroys) {
  for (bool changed = true; changed;) {
    changed = false;

    for (const auto &record : cleanups)
      if (symbols.destructible(record)) changed |= destroys.insert(record).second;

    std::set<std::string> pending = destroys;

    while (!pending.empty()) {
      const auto record = *pending.begin();
      pending.erase(pending.begin());

      for (const auto &field : symbols.records.at(record).fields) {
        if (recordValue(field.type) && symbols.destructible(field.type.record) &&
            destroys.insert(field.type.record).second) {
          pending.insert(field.type.record);
          changed = true;
        }

        if (field.type.role == Type::Owner && symbols.needsCleanup(field.type.pointee()))
          changed |= cleanups.insert(field.type.record).second;

        if (dynamicArray(field.type) && recordValue(*field.type.element) &&
            symbols.needsCleanup(*field.type.element))
          changed |= cleanups.insert(field.type.element->record).second;
      }
    }
  }
}
static std::string buildTestRunner(const Program &program, const std::set<std::string> &nativeSymbols,
                                   Target target) {
  // Collect container-level SetupOnce/TeardownOnce hooks first.
  std::map<std::string, int> suiteIndex;
  std::vector<TestSuiteHooks> suites;
  for (const auto &function : program) {
    if (function.testKind != TestKind::SetupOnce && function.testKind != TestKind::TeardownOnce) continue;
    auto [it, inserted] = suiteIndex.emplace(function.testContainer, static_cast<int>(suites.size()));
    if (inserted) suites.push_back({});
    const std::string symbol = "@duck." + function.name.text;
    if (function.testKind == TestKind::SetupOnce) suites[it->second].setupSymbol = symbol;
    else suites[it->second].teardownSymbol = symbol;
  }
  // Sorted so output order does not depend on the order of the input files.
  std::vector<TestCaseInfo> cases;
  for (const auto &function : program) {
    if (function.testKind != TestKind::Case) continue;
    auto it = suiteIndex.find(function.testContainer);
    cases.push_back({function.testName, "@duck." + function.name.text, it != suiteIndex.end() ? it->second : -1});
  }

  std::sort(cases.begin(), cases.end(), [](const TestCaseInfo &a, const TestCaseInfo &b) { return a.name < b.name; });
  return testRunnerIR(cases, suites, nativeSymbols, target);
}
// LLVM counts type sizes in bits. Reject overflow before a constant GEP
// could wrap to a smaller allocation. Use an upper bound on alignment for
// our 64-bit targets. LLVM still computes the actual ABI size and offsets.
static constexpr uint64_t MaxStorageBytes = UINT64_MAX / 8;
Symbols::Layout Symbols::storage(const Type &type, const Token &at) const {
  if (fixedArray(type)) {
    auto layout = storage(*type.element, at);
    if (type.extent > MaxStorageBytes / layout.bytes) fail(at, "fixed array storage is too large");
    layout.bytes *= type.extent;
    layout.scalars *= type.extent;
    return layout;
  }
  if (recordValue(type)) {
    if (const auto found = layouts.find(type.record); found != layouts.end()) return found->second;
    // The first pass validates names and cycles. The second pass below
    // checks the actual nested layout once its children have been sized.
    return {1, 1, 1};
  }
  if (integral(type)) {
    const auto bytes = uint64_t(integerWidth(type) / 8);
    uint64_t alignment = 1;
    while (alignment < bytes && alignment < 16) alignment *= 2;
    return {(bytes + alignment - 1) & ~(alignment - 1), alignment, 1};
  }
  if (type == Type::Bool) return {1, 1, 1};
  if (type == Type::Float || type == Type::Char || type == Type::Date || enumValue(type)) return {4, 4, 1};
  if (type == Type::DateTime) return {16, 8, 2};
  if (decimalValue(type)) return {48, 16, 2};
  return {8, 8, 1};
}

static void cacheLayouts(Symbols &symbols, const std::vector<const Record *> &order) {
  symbols.layouts.reserve(order.size());
  for (const auto *record : order) {
    const auto &name = record->name.text.str();
    Symbols::Layout layout;
    for (const auto &field : record->fields) {
      const auto part = symbols.storage(field.type, field.name);
      layout.alignment = std::max(layout.alignment, part.alignment);
      layout.bytes = ((layout.bytes + part.alignment - 1) & ~(part.alignment - 1)) + part.bytes;
      if (layout.bytes > MaxStorageBytes) fail(field.name, "container storage is too large");
      layout.scalars += part.scalars;
      if (field.initializer || managedValue(field.type) || (recordValue(field.type) && part.defaults))
        layout.defaults = true;
    }
    if (record->fields.empty()) layout.bytes = layout.scalars = 1;
    layout.bytes = (layout.bytes + layout.alignment - 1) & ~(layout.alignment - 1);
    if (layout.bytes > MaxStorageBytes) fail(record->name, "container storage is too large");

    // All inline children are already cached. For a diamond of embedded
    // records each field is examined a bounded number of times.
    layout.managed = symbols.managedRecord(name);
    layout.destructible = symbols.destructible(name);
    Type type = Type::Record;
    type.record = name;
    layout.zero = symbols.zeroDefault(type);
    symbols.layouts.emplace(name, layout);
  }
}

// Fills `module` as far as the program allows; what fails is thrown.
static void checkInto(CheckedModule &module, const Program &program, const Program &imports, const CheckOptions &options) {
  const bool entry = options.entry, tests = options.tests, parallel = options.parallel;
  auto &symbols = module.symbols;
  auto &imported = module.imported;
  auto &declarations = module.declarations;
  auto &generated = module.generated;
  auto &evaluatedFunctions = module.functions;
  auto &analyses = module.analyses;
  auto &atomicStatics = module.atomicStatics;
  // Each module emits its own member tables, so only the defining module may
  // add members; otherwise indices from the two modules would disagree.
  rejectImportedEnumExtensions(program, imports);
  symbols = collectSymbols(program, entry);

  if (options.names) symbols.constants = std::make_shared<ConstantAnalyses>();
  // A wasm64 page never exits.
  symbols.exitCleanup = options.target == Target::Wasm64 ? ExitCleanup::None
                        : freeStatics                    ? ExitCleanup::Full
                                                         : ExitCleanup::UserCode;

  for (const auto &source : program.sources) symbols.sources.insert(sourceKey(source));
  for (const auto &source : imports.sources) symbols.importedSources.insert(sourceKey(source));

  for (const auto &function : program)
    if (function.script) symbols.scripts.emplace(sourceKey(sourcePath(function.name.source)), function.name.text);

  if (!entry && !tests && symbols.count("Main"))
    for (const auto &f : program)
      if (f.name.text == Tok::Main)
        fail(f.name, "library module cannot define Main");

  imported = collectSymbols(imports, false);
  // Only the defining module may add instance members; an importer that
  // extended the container would disagree about its layout.
  mergeImportedSymbols(symbols, imported, program, imports);
  // Only the defining module may change a container's layout.
  rejectImportedMarkupStorage(symbols, program);
  resolveInheritance(symbols);
  resolveProperties(symbols, {&program, &imports}, {&symbols, &imported});
  validateOverrides(symbols);
  resolveAttributes(symbols);
  std::vector<const Record *> layoutOrder;
  validateLayouts(symbols, &layoutOrder);
  cacheLayouts(symbols, layoutOrder);
  validateLifetimes(symbols);

  for (const auto &[name, info] : symbols.statics) symbols.validateType(info.type, info.declaration);

  resolveFieldDefaults(symbols);
  for (const auto *record : layoutOrder) {
    const auto &name = record->name.text.str();
    symbols.layouts.at(name).runtime = symbols.runtimeDefaults(name);
  }
  resolveStaticInitializers(symbols);
  resolveReturnRoles(symbols, {&program, &imports}, {&symbols, &imported});
  validateOverrides(symbols); // Inferred roles are part of a method's signature.
  validateImportedSignatures(symbols, imported);
  validateNativeSymbols(symbols);
  // A scope builds a value from its type's default when it is first used.
  validateScopedStorage(symbols);
  declarations = imported;

  for (const auto &[name, signature] : symbols)
    if (!signature.nativeSymbol.empty()) declarations.emplace(name, signature);

  // A native declaration spells an enum as its underlying type.
  declarations.enums.insert(symbols.enums.begin(), symbols.enums.end());

  phase("symbols");
  generated = generateInitializers(symbols, declarations);
  phase("generate initializers");
  module.stage = CheckedModule::Stage::Declarations;
  // Signatures are settled and each body is checked on its own, so an error
  // in one function cannot cause a false one in another: report them all.
  std::vector<CompileError> errors;

  for (const auto &function : program) evaluatedFunctions.push_back(&function);

  for (const auto &function : generated) evaluatedFunctions.push_back(&function);

  // The workers analyze functions in any order, each into its own slot, so the
  // results are in program order, as one thread would leave them, without
  // being moved again: a FunctionAnalysis holds dozens of maps and sets, and
  // moving one of those allocates under MSVC. Failures are kept by position
  // and reported in program order.
  analyses.resize(evaluatedFunctions.size());
  module.failed.resize(evaluatedFunctions.size());

  if (options.names) module.names.resize(evaluatedFunctions.size());

  module.joined = program.joined || std::any_of(program.begin(), program.end(), [](const Function &f) { return f.script; });
  const auto *settled = options.errorsOnly && !module.joined ? options.settled : nullptr;
  {
    AnalysisContext context;
    std::vector<std::exception_ptr> failures(evaluatedFunctions.size());
    const auto workers = std::min(evaluatedFunctions.size(), options.workers ? options.workers : Workers);
    const bool timed = timingEnabled();
    std::vector<double> seconds(timed ? evaluatedFunctions.size() : 0);

    parallelFor(evaluatedFunctions.size(), [&](size_t i) {
      if (settled && settled->count(evaluatedFunctions[i]->name.source)) return;

      const auto start = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};

      try {
        analyses[i] = analyzeFunction(*evaluatedFunctions[i], symbols, &context, &analyses[i],
                                      options.names ? &module.names[i] : nullptr);
      } catch (...) {
        failures[i] = std::current_exception();
      }

      if (timed) seconds[i] = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    }, workers);

    // The work done across all workers, and the functions that took longest:
    // one long function can hold the phase up after the others finish.
    if (timingEnabled()) {
      std::vector<std::pair<double, const Function *>> slowest;
      double total = 0;

      for (size_t i = 0; i < evaluatedFunctions.size(); ++i) {
        total += seconds[i];
        slowest.push_back({seconds[i], evaluatedFunctions[i]});
      }

      std::sort(slowest.begin(), slowest.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
      std::fprintf(stderr, "duckc:   analyze %zu functions, %.3fs of work on %zu workers\n", slowest.size(), total, workers);

      for (size_t i = 0; i < slowest.size() && i < 10; ++i)
        std::fprintf(stderr, "duckc:   analyze %-38s %8.3fs  %s:%d\n", slowest[i].second->name.text.c_str(), slowest[i].first,
                     sourcePath(slowest[i].second->name.source).c_str(), slowest[i].second->name.line);
    }

    for (size_t i = 0; i < evaluatedFunctions.size(); ++i) {
      if (!failures[i]) continue;

      module.failed[i] = 1;

      try {
        std::rethrow_exception(failures[i]);
      } catch (const CompileError &error) {
        errors.push_back(error);
      }
    }
  }

  if (!errors.empty()) throw CompileErrors(std::move(errors));

  module.stage = CheckedModule::Stage::Bodies;
  phase("analyze functions");

  if (options.errorsOnly && !module.joined) {
    module.stage = CheckedModule::Stage::Complete;
    return;
  }

  evaluateCompileTimeCalls(evaluatedFunctions, analyses);
  markUnwinders(analyses, evaluatedFunctions, imports);
  // Exec paths are literals, so a file nothing runs is known here. Its
  // statements would otherwise be dead code that looks like it executes.
  rejectUnusedScripts(program, analyses);
  phase("compile-time calls");
  {
    // Imported bodies are not visible, so their effects stay unknown.
    const auto scheduling = indexScheduling(program, symbols);
    const auto effects = summarizeEffects(program, analyses, symbols, entry, &scheduling, options.workers);
    phase("summarize effects");
    markReleaseFreeCalls(program, analyses, symbols, entry, scheduling);
    if (auto atomics = checkTaskStatics(evaluatedFunctions, analyses, effects, symbols, entry, &scheduling);
        !atomics.empty()) {
      atomicStatics = std::make_shared<const std::set<std::string>>(std::move(atomics));

      for (auto &analysis : analyses) analysis.atomicStatics = atomicStatics;
    }

    for (size_t i = 0; i < evaluatedFunctions.size(); ++i)
      if (i < program.size() || !analyses[i].parallelGroups.empty() || !analyses[i].detached.empty())
        planOrderedBlocks(*evaluatedFunctions[i], effects, symbols, analyses[i], entry, parallel, &scheduling);
    phase("plan ordered blocks");

    if (parallel && !options.errorsOnly) {
      // The cost model reads callees' types and call targets, all already
      // settled. A worker only writes its own function's task annotations.
      auto schedule = [&](size_t i) {
        scheduleTasks(program, i, effects, symbols, analyses, entry, &scheduling);
      };
      if (program.size() < 64 || options.workers == 1) {
        for (size_t i = 0; i < program.size(); ++i) schedule(i);
      } else {
        std::vector<std::exception_ptr> failures(program.size());
        parallelFor(program.size(), [&](size_t i) {
          try {
            schedule(i);
          } catch (...) {
            failures[i] = std::current_exception();
          }
        }, options.workers ? options.workers : Workers);
        for (const auto &failure : failures)
          if (failure) std::rethrow_exception(failure);
      }
    }
    phase("schedule tasks");
  }
  module.stage = CheckedModule::Stage::Complete;
}
std::unique_ptr<CheckedModule> checkModule(const Program &program, const Program &imports, const CheckOptions &options) {
  auto module = std::make_unique<CheckedModule>();

  if (!options.tolerant) {
    checkInto(*module, program, imports, options);
    return module;
  }

  try {
    checkInto(*module, program, imports, options);
  } catch (const CompileErrors &found) {
    module->errors = found.errors;
  } catch (const CompileError &error) {
    module->errors.push_back(error);
  }

  return module;
}
std::string compileModule(const Program &program, const Program &imports,
                          bool entry, bool parallel, bool tests, Target target) {
  if (target == Target::Wasm64) {
    parallel = false;
    if (tests) throw std::runtime_error("the wasm64 test runner is unavailable");
  }

  CheckOptions options;
  options.entry = entry;
  options.parallel = parallel;
  options.tests = tests;
  options.target = target;
  auto checked = checkModule(program, imports, options);
  auto module = generateModule(program, *checked, options);

  // Deliberately never freed (see keepCompileStateUntilExit): leaving it
  // behind leaves nothing large for the return to destroy.
  if (keepStateUntilExit) checked.release();

  return module;
}
std::string generateModule(const Program &program, const CheckedModule &checked, const CheckOptions &options) {
  const bool entry = options.entry, tests = options.tests;
  const auto target = options.target;
  const auto &symbols = checked.symbols;
  const auto &declarations = checked.declarations;
  const auto &evaluatedFunctions = checked.functions;
  const auto &analyses = checked.analyses;
  const auto &atomicStatics = checked.atomicStatics;
  std::set<std::string> nativeSymbols;

  for (const auto &[name, signature] : declarations) {
    (void)name;

    if (!signature.nativeSymbol.empty()) nativeSymbols.insert(signature.nativeSymbol);
  }

  // Each function lowers on its own, so the workers take them in any order;
  // fragments stay in program order, then the generated initializers.
  std::vector<FunctionIR> fragments(evaluatedFunctions.size());
  const bool timed = timingEnabled();
  const auto workers = std::min(evaluatedFunctions.size(), options.workers ? options.workers : Workers);
  std::vector<double> seconds(timed ? evaluatedFunctions.size() : 0);
  std::vector<std::exception_ptr> loweringFailures(evaluatedFunctions.size());
  const LoweringContext context(symbols, entry);

  parallelFor(evaluatedFunctions.size(), [&](size_t i) {
    const auto start = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};

    try {
      fragments[i] = lowerFunction(*evaluatedFunctions[i], symbols, analyses[i], &context);
      if (atomicStatics) makeStaticsAtomic(fragments[i].definition, *atomicStatics, symbols);
    } catch (...) {
      loweringFailures[i] = std::current_exception();
    }

    if (timed) seconds[i] = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  }, workers);

  for (const auto &failure : loweringFailures)
    if (failure) std::rethrow_exception(failure);

  // The program's functions that took longest to lower, since that phase usually dominates.
  if (timingEnabled()) {
    std::vector<std::pair<double, const Function *>> lowering;
    double total = 0;

    for (const auto s : seconds) total += s;

    for (size_t i = 0; i < program.size(); ++i) lowering.push_back({seconds[i], &program[i]});

    std::sort(lowering.begin(), lowering.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
    std::fprintf(stderr, "duckc:   lower %zu functions, %.3fs of work on %zu workers\n", seconds.size(), total, workers);
    for (size_t i = 0; i < lowering.size() && i < 10; ++i)
      std::fprintf(stderr, "duckc:   lower %-40s %8.3fs  %s:%d\n", lowering[i].second->name.text.c_str(), lowering[i].first,
                   sourcePath(lowering[i].second->name.source).c_str(), lowering[i].second->name.line);
  }

  phase("lower functions");
  // A heap cleanup can release a func field in a function that never touches one.
  markFieldRuntimes(symbols, fragments);
  std::set<std::string> cleanups, destroys;
  std::set<DispatchTable> tables;
  std::set<std::string> types;
  std::map<std::string, std::string> helpers;

  for (const auto &fragment : fragments) {
    types.insert(fragment.types.begin(), fragment.types.end());
    helpers.insert(fragment.helpers.begin(), fragment.helpers.end());
    tables.insert(fragment.tables.begin(), fragment.tables.end());
    cleanups.insert(fragment.cleanups.begin(), fragment.cleanups.end());
    destroys.insert(fragment.destroys.begin(), fragment.destroys.end());
  }

  // A destructible heap payload's cleanup destroys it first, and a destroy
  // routine frees dynamic arrays whose container elements use their cleanup.
  closeCleanupSets(symbols, cleanups, destroys);
  std::string helperIR;

  for (const auto &[symbol, definition] : helpers) {
    (void)symbol;
    helperIR += definition;
  }

  const std::string runner = tests ? buildTestRunner(program, nativeSymbols, target) : std::string();
  // Built in one string: each part is appended in place, the function bodies
  // included, so the module is not copied on the way out.
  std::string module = emitRecords(symbols);
  module += helperIR;
  module += emitEnums(symbols);
  module += emitStatics(symbols);

  // Every module with statics shares one list of statics to destroy at exit.
  if (symbols.exitCleanup != ExitCleanup::None &&
      std::any_of(symbols.statics.begin(), symbols.statics.end(), [](const auto &s) { return !s.second.imported; })) {
    if (!nativeSymbols.count("atexit")) module += "declare i32 @atexit(ptr)\n";

    nativeSymbols.insert("atexit"); // Declared now, for the runtimes after.
    module += staticExitIR();
  }

  module += emitCleanups(symbols, cleanups);
  module += emitDestroys(symbols, destroys);
  module += emitTables(symbols, tables, types);
  module += emitDeclarations(declarations);
  assembleModuleInto(module, fragments, entry, nativeSymbols, entry && !symbols.at("Main").parameters.empty(),
                     fileFields(symbols), target, taskFields(symbols));
  module += runner;
  phase("emit module");
  // The types go first; inserting shifts the module within its own storage.
  module.insert(0, emitNativeMathTypes(symbols, module));
  // LLVM requires a named struct definition before its constant initializer.
  module += emitReferencedDefaults(symbols, module);
  phase("emit native math types");
  if (target == Target::Wasm64) module.insert(0, "target triple = \"wasm64-unknown-emscripten\"\n");
  // ELF has no default libraries: the module names the C math library, which
  // lld reads from the object (GNU ld needs -lm instead).
  if (target == Target::Linux) addDependentLibrary(module, "m");

  // Left for the system to reclaim at exit, as the checked module is.
  if (keepStateUntilExit) new std::vector<FunctionIR>(std::move(fragments));

  return module;
}
} // namespace duck
