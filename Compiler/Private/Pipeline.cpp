#include "Pipeline.h"
#include "Timing.h"
#include "Workers.h"
#include <atomic>
#include <exception>
#include <algorithm>

namespace duck {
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
      if (taskValue(field.type)) return true;

  return false;
}
// Appends what assembleModule returns to `module`. The function bodies are
// most of a module, often tens of megabytes, so the string grows once to
// hold them and is never copied whole.
static void assembleModuleInto(std::string &module, const std::vector<FunctionIR> &functions, bool entry,
                               const std::set<std::string> &nativeSymbols, bool mainArguments, bool fileFields,
                               Target target, bool taskFields) {
  module +=
      "; Duck bootstrap LLVM IR\ndeclare i32 @printf(ptr, ...)\n"
      "declare double @llvm.floor.f64(double)\ndeclare void @llvm.trap()\n"
      "declare void @llvm.memset.p0.i64(ptr, i8, i64, i1)\n"
      "declare void @llvm.memmove.p0.p0.i64(ptr, ptr, i64, i1)\n";
  if (!nativeSymbols.count("fflush")) module += "declare i32 @fflush(ptr)\n";

  // All entry points register slot zero, even when only an imported module
  // uses the scheduler. Native-created threads keep their null TLS slot.
  module += R"IR(%duck.thread.slot = type { i32, ptr, ptr, ptr }
$duck$thread.main = comdat any
$duck$thread.self = comdat any
@duck$thread.main = linkonce_odr global %duck.thread.slot { i32 1, ptr null, ptr null, ptr null }, comdat
@duck$thread.self = linkonce_odr thread_local global ptr null, comdat
)IR";
  bool needsText = false, needsBig = false, needsDecimal = false, needsCollections = mainArguments;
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

  needsCollections = needsCollections || needsMarkup;

  for (const auto &f : functions) {
    needsBig = needsBig || f.usesBigRuntime;
    needsDecimal = needsDecimal || f.usesDecimalRuntime;
    needsCollections = needsCollections || f.usesCollectionRuntime;
  }

  // big storage shares the text reference count and the wide digit printer;
  // collections release text and big elements through it.
  for (const auto &f : functions) needsText = needsText || f.usesTextRuntime || needsBig || needsCollections || needsFile;

  bool needsHeap = needsMarkup;

  for (const auto &f : functions) needsHeap = needsHeap || f.usesHeapRuntime;
  const bool needsTasks =
      taskFields || std::any_of(functions.begin(), functions.end(), [](const auto &f) { return f.usesTaskRuntime; });
  if (needsText || needsHeap || needsFunc || needsScope || needsTasks) {
    if (!nativeSymbols.count("malloc")) module += "declare ptr @malloc(i64)\n";
    if (!nativeSymbols.count("free")) module += "declare void @free(ptr)\n";
  }

  // Scopes and tasks both register exit handlers: declare atexit once for both.
  auto runtimeSymbols = nativeSymbols;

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

  const bool needsLocks = std::any_of(functions.begin(), functions.end(), [](const auto &f) { return f.usesLockRuntime; });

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
    if (needsFile) throw std::runtime_error("the built-in file API is unavailable on the wasm64 target");
    for (const auto &f : functions)
      if (f.definition.find("@duck.detached$") != std::string::npos)
        throw std::runtime_error("tasks started with P{ } are unavailable on the wasm64 target");
  } else {
    if (needsTasks || needsLocks) module += lockRuntimeIR(nativeSymbols);
    if (needsTasks) module += taskRuntimeIR(runtimeSymbols);
  }
  if (needsText) module += textRuntimeIR();
  if (needsFile) module += fileRuntimeIR(nativeSymbols);
  if (needsCollections) module += collectionRuntimeIR();
  if (needsMarkup) module += markupRuntimeIR();
  if (needsCollections && needsBig) module += collectionBigKeyIR();

  bool needsCalendar = false;

  for (const auto &f : functions) needsCalendar = needsCalendar || f.usesCalendarRuntime;
  if (needsCalendar) module += calendarRuntimeIR();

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
static std::atomic<bool> keepStateUntilExit{false};
void keepCompileStateUntilExit(bool keep) { keepStateUntilExit = keep; }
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

    for (bool changed = true; changed;) {
      changed = false;

      for (size_t i = 0; i < analyses.size(); ++i) {
        if (unwinders->count(evaluatedFunctions[i]->name.text)) continue;

        for (const auto &[call, target] : analyses[i].callTargets) {
          (void)call;

          if (unwinders->count(target)) {
            unwinders->insert(evaluatedFunctions[i]->name.text);
            changed = true;
            break;
          }
        }
      }
    }

    for (auto &analysis : analyses) {
      analysis.unwinders = unwinders;
      analysis.unwindIndirect = true;
    }
  }
}
static void rejectUnusedScripts(const Program &program, const std::vector<FunctionAnalysis> &analyses) {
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
static std::string buildTestRunner(const Program &program, const std::set<std::string> &nativeSymbols) {
  // Sorted so output order does not depend on the order of the input files.
  std::vector<std::pair<std::string, std::string>> cases;

  for (const auto &function : program)
    if (!function.testName.empty()) cases.emplace_back(function.testName, "@duck." + function.name.text);

  std::sort(cases.begin(), cases.end());
  return testRunnerIR(cases, nativeSymbols);
}
std::string compileModule(const Program &program, const Program &imports,
                          bool entry, bool parallel, bool tests, Target target) {
  if (target == Target::Wasm64) {
    parallel = false;
    if (tests) throw std::runtime_error("the wasm64 test runner is unavailable");
  }
  // Each module emits its own member tables, so only the defining module may
  // add members; otherwise indices from the two modules would disagree.
  rejectImportedEnumExtensions(program, imports);
  auto symbols = collectSymbols(program, entry);

  for (const auto &source : program.sources) symbols.sources.insert(sourceKey(source));
  for (const auto &source : imports.sources) symbols.importedSources.insert(sourceKey(source));

  for (const auto &function : program)
    if (function.script) symbols.scripts.emplace(sourceKey(sourcePath(function.name.source)), function.name.text);

  if (!entry && !tests && symbols.count("Main"))
    for (const auto &f : program)
      if (f.name.text == Tok::Main)
        fail(f.name, "library module cannot define Main");

  auto imported = collectSymbols(imports, false);
  // Only the defining module may add instance members; an importer that
  // extended the container would disagree about its layout.
  mergeImportedSymbols(symbols, imported, program, imports);
  // Only the defining module may change a container's layout.
  rejectImportedMarkupStorage(symbols, program);
  resolveInheritance(symbols);
  resolveProperties(symbols, {&program, &imports}, {&symbols, &imported});
  validateOverrides(symbols);
  resolveAttributes(symbols);
  validateLayouts(symbols);
  validateLifetimes(symbols);

  for (const auto &[name, info] : symbols.statics) symbols.validateType(info.type, info.declaration);

  resolveFieldDefaults(symbols);
  resolveStaticInitializers(symbols);
  resolveReturnRoles(symbols, {&program, &imports}, {&symbols, &imported});
  validateOverrides(symbols); // Inferred roles are part of a method's signature.
  validateImportedSignatures(symbols, imported);
  validateNativeSymbols(symbols);
  // A scope builds a value from its type's default when it is first used.
  validateScopedStorage(symbols);
  auto declarations = imported;

  for (const auto &[name, signature] : symbols)
    if (!signature.nativeSymbol.empty()) declarations.emplace(name, signature);

  // A native declaration spells an enum as its underlying type.
  declarations.enums.insert(symbols.enums.begin(), symbols.enums.end());

  phase("symbols");
  auto generated = generateInitializers(symbols, declarations);
  phase("generate initializers");
  // Signatures are settled and each body is checked on its own, so an error
  // in one function cannot cause a false one in another: report them all.
  std::vector<CompileError> errors;
  std::vector<const Function *> evaluatedFunctions;

  for (const auto &function : program) evaluatedFunctions.push_back(&function);

  for (const auto &function : generated) evaluatedFunctions.push_back(&function);

  // The workers analyze functions in any order, each into its own slot, so the
  // results are in program order, as one thread would leave them, without
  // being moved again: a FunctionAnalysis holds dozens of maps and sets, and
  // moving one of those allocates under MSVC. Failures are kept by position
  // and reported in program order.
  std::vector<FunctionAnalysis> analyses(evaluatedFunctions.size());
  {
    AnalysisContext context;
    std::vector<std::exception_ptr> failures(evaluatedFunctions.size());
    std::vector<double> seconds(evaluatedFunctions.size());

    parallelFor(evaluatedFunctions.size(), [&](size_t i) {
      const auto start = std::chrono::steady_clock::now();

      try {
        analyses[i] = analyzeFunction(*evaluatedFunctions[i], symbols, &context);
      } catch (...) {
        failures[i] = std::current_exception();
      }

      seconds[i] = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    });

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
      std::fprintf(stderr, "duckc:   analyze %zu functions, %.3fs of work on %zu workers\n", slowest.size(), total, Workers);

      for (size_t i = 0; i < slowest.size() && i < 10; ++i)
        std::fprintf(stderr, "duckc:   analyze %-38s %8.3fs  %s:%d\n", slowest[i].second->name.text.c_str(), slowest[i].first,
                     sourcePath(slowest[i].second->name.source).c_str(), slowest[i].second->name.line);
    }

    for (size_t i = 0; i < evaluatedFunctions.size(); ++i) {
      if (!failures[i]) continue;

      try {
        std::rethrow_exception(failures[i]);
      } catch (const CompileError &error) {
        errors.push_back(error);
      }
    }
  }

  if (!errors.empty()) throw CompileErrors(std::move(errors));

  phase("analyze functions");
  evaluateCompileTimeCalls(evaluatedFunctions, analyses);
  markUnwinders(analyses, evaluatedFunctions, imports);
  // Exec paths are literals, so a file nothing runs is known here. Its
  // statements would otherwise be dead code that looks like it executes.
  rejectUnusedScripts(program, analyses);
  phase("compile-time calls");
  {
    // Imported bodies are not visible, so their effects stay unknown.
    const auto scheduling = indexScheduling(program, symbols);
    const auto effects = summarizeEffects(program, analyses, symbols, entry, &scheduling);
    phase("summarize effects");
    markReleaseFreeCalls(program, analyses, symbols, entry, scheduling);
    checkTaskStatics(evaluatedFunctions, analyses, effects, symbols, entry, &scheduling);

    for (size_t i = 0; i < evaluatedFunctions.size(); ++i)
      if (i < program.size() || !analyses[i].parallelGroups.empty() || !analyses[i].detached.empty())
        planOrderedBlocks(*evaluatedFunctions[i], effects, symbols, analyses[i], entry, parallel, &scheduling);
    phase("plan ordered blocks");

    if (parallel)
      for (size_t i = 0; i < program.size(); ++i)
        scheduleTasks(program, i, effects, symbols, analyses, entry, &scheduling);
    phase("schedule tasks");
  }
  std::set<std::string> nativeSymbols;

  for (const auto &[name, signature] : declarations) {
    (void)name;

    if (!signature.nativeSymbol.empty()) nativeSymbols.insert(signature.nativeSymbol);
  }

  // Each function lowers on its own, so the workers take them in any order;
  // fragments stay in program order, then the generated initializers.
  std::vector<FunctionIR> fragments(evaluatedFunctions.size());
  std::vector<double> seconds(evaluatedFunctions.size());
  std::vector<std::exception_ptr> loweringFailures(evaluatedFunctions.size());
  const LoweringContext lowering(symbols);

  parallelFor(evaluatedFunctions.size(), [&](size_t i) {
    const auto start = std::chrono::steady_clock::now();

    try {
      fragments[i] = lowerFunction(*evaluatedFunctions[i], symbols, analyses[i], &lowering);
    } catch (...) {
      loweringFailures[i] = std::current_exception();
    }

    seconds[i] = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  });

  for (const auto &failure : loweringFailures)
    if (failure) std::rethrow_exception(failure);

  // The program's functions that took longest to lower, since that phase usually dominates.
  if (timingEnabled()) {
    std::vector<std::pair<double, const Function *>> lowering;
    double total = 0;

    for (const auto s : seconds) total += s;

    for (size_t i = 0; i < program.size(); ++i) lowering.push_back({seconds[i], &program[i]});

    std::sort(lowering.begin(), lowering.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
    std::fprintf(stderr, "duckc:   lower %zu functions, %.3fs of work on %zu workers\n", seconds.size(), total, Workers);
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

  const std::string runner = tests ? buildTestRunner(program, nativeSymbols) : std::string();
  // Built in one string: each part is appended in place, the function bodies
  // included, so the module is not copied on the way out.
  std::string module = emitRecords(symbols);
  module += helperIR;
  module += emitEnums(symbols);
  module += emitStatics(symbols);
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
  phase("emit native math types");
  if (target == Target::Wasm64) module.insert(0, "target triple = \"wasm64-unknown-emscripten\"\n");

  if (keepStateUntilExit) {
    // Deliberately never freed (see keepCompileStateUntilExit): moving these
    // out leaves nothing large for the return to destroy.
    struct Kept {
      Symbols symbols, imported, declarations;
      std::vector<Function> generated;
      std::vector<FunctionAnalysis> analyses;
      std::vector<FunctionIR> fragments;
    };
    new Kept{std::move(symbols),   std::move(imported), std::move(declarations),
             std::move(generated), std::move(analyses), std::move(fragments)};
  }

  return module;
}
} // namespace duck
