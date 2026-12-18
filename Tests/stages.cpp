#include "Frontend.h"
#include "Pipeline.h"
#include <future>
#include <iostream>

namespace {
void check(bool value, const std::string &message) {
  if (!value)
    throw std::runtime_error(message);
}
template <class Work> void rejects(Work work, const std::string &message) {
  try {
    work();
  } catch (const std::runtime_error &error) {
    check(std::string(error.what()).find(message) != std::string::npos,
          "unexpected diagnostic: " + std::string(error.what()));
    return;
  }
  throw std::runtime_error("expected rejection: " + message);
}

void checkFrontend() {
  // A zero hardware concurrency hint must still run the second round,
  // even when the caller supplied all of its sources after lexing.
  duck::FrontendOptions options;
  options.workers = 0;
  duck::Frontend loader({}, {}, options);
  duck::SourceTexts texts;
  loader.lexAll(texts);
  loader.inputs.sources.push_back({false, duck::lex("Main() {}")});
  auto parsed = loader.parseAll(false);
  check(parsed.size() == 1 && !parsed.front().failure && parsed.front().unit.size() == 1,
        "zero workers must fall back to one");

  // Fill several literal blocks on different workers, requesting the same
  // identifiers in opposite orders. Their views must outlive the sources.
  constexpr size_t count = 10000;
  auto words = [count](bool reverse) {
    std::string input;
    for (size_t i = 0; i < count; ++i)
      input += "IdentifierNumber" + std::to_string(reverse ? count - 1 - i : i) + " ";
    return duck::lex(input);
  };
  auto job = std::async(std::launch::async, words, true);
  auto forward = words(false);
  auto reverse = job.get();
  check(forward.size() == count + 1 && reverse.size() == count + 1, "wrong identifier count");
  for (size_t i = 0; i < count; ++i)
    check(forward[i].text == reverse[count - 1 - i].text &&
              forward[i].text.str() == "IdentifierNumber" + std::to_string(i),
          "token text did not survive interning on multiple workers");

  // Growing, shrinking and nested replacements all have to be reversible.
  // Include enough calls to move and grow the gap several times.
  std::string source = "M #{ macro One() { 1 } }\n"
                       "macro Add(int n) { n + M.One() }\n"
                       "Main() {\n";
  for (int i = 0; i < 128; ++i) source += "Print(Add(M.One()))\n";
  for (bool valid : {true, false}) {
    auto tokens = duck::lex(source + (valid ? "}\n" : "Print(}\n"));
    std::set<std::string> names;
    duck::MacroTable macros;
    duck::collectNamesAndMacros(tokens, names, macros);
    auto original = tokens;
    auto parse = [&] { return duck::parseKeeping(tokens, names, macros, true); };
    if (valid) check(parse().front().body.size() == 128, "lost a macro call");
    else rejects(parse, "expected identifier");
    check(original.size() == tokens.size(), "macro restoration lost tokens");
    for (size_t i = 0; i < tokens.size(); ++i)
      check(tokens[i].text == original[i].text && tokens[i].line == original[i].line &&
                tokens[i].column == original[i].column && !tokens[i].origin && !tokens[i].mark,
            "macro expansion leaked into the original source");
  }

  std::string result = "int";
  for (int i = 0; i < 40; ++i) result = "func " + result + "()";
  const auto functions = duck::parse(duck::lex("F(" + result + " callback) {}"));
  const auto *type = &functions.front().params.front().type;
  for (int i = 0; i < 40; ++i) {
    check(type->signature != nullptr, "lost a nested function result");
    type = &type->signature->result;
  }
  check(*type == duck::Type::Int, "wrong nested function result type");

  std::string parameter = "int";
  for (int i = 0; i < 40; ++i) parameter = "func (int, " + parameter + ")";
  const auto callbacks = duck::parse(duck::lex("F(" + parameter + " callback) {}"));
  type = &callbacks.front().params.front().type;
  for (int i = 0; i < 40; ++i) {
    check(type->signature && type->signature->parameters.size() == 2, "lost a nested function parameter");
    type = &type->signature->parameters.back().type;
  }
  check(*type == duck::Type::Int, "wrong nested function parameter type");
}
} // namespace
int main() {
  try {
    checkFrontend();
    const auto tokens = duck::lex("// comment\nMain() { Print(\"text\") }");
    check(tokens.size() > 1 && tokens[0].text == duck::Tok::Newline &&
              tokens[1].text == duck::Tok::Main && tokens[1].line == 2 &&
              tokens[1].column == 1,
          "token source locations must survive tokenization");
    rejects([] { duck::lex("/* unterminated"); }, "unterminated comment");
    rejects([] { duck::parse(duck::lex("Main() {")); }, "expected '}'");

    auto invalid = duck::parse(duck::lex("Main() { int n = true }"));
    const auto invalidSymbols = duck::collectSymbols(invalid);
    rejects([&] { duck::analyzeFunction(invalid.front(), invalidSymbols); },
            "type mismatch");
    auto uninitialized = duck::parse(duck::lex("Main() { int n\nPrint(n) }"));
    const auto uninitializedSymbols = duck::collectSymbols(uninitialized);
    rejects(
        [&] {
          duck::analyzeFunction(uninitialized.front(), uninitializedSymbols);
        },
        "read before assignment");
    auto duplicate = duck::parse(duck::lex("Main() {}\nMain() {}"));
    rejects([&] { duck::collectSymbols(duplicate); },
            "duplicate or reserved function");
    rejects([] { duck::compile(duck::parse(duck::lex("A { A [2][3] Loop }\nMain() {}"))); },
            "recursive container field requires a pointer");
    rejects([] { duck::compile(duck::parse(duck::lex("A { B [2][3] Items }\nB { A Back }\nMain() {}"))); },
            "recursive container field requires a pointer");
    rejects([] { duck::compile(duck::parse(duck::lex("A { B* Child() }\nB { A Back }\nMain() {}"))); },
            "owning field 'Child' would build 'B' without end");
    rejects([] { duck::compile(duck::parse(duck::lex("A { B Child }\nB { A* Back() }\nMain() {}"))); },
            "owning field 'Back' would build 'A' without end");
    check(!duck::compile(duck::parse(duck::lex("A { B* Child :: null }\nB { A Back }\nMain() {}"))).empty(),
          "an empty owner must break the construction cycle");
    std::vector<duck::Program> units;
    units.push_back(
        duck::parse(duck::lex("Main() { Print(Helper()) }", duck::registerSource("main.dk"))));
    units.push_back(
        duck::parse(duck::lex("int Helper() { return 4 }", duck::registerSource("helper.dk"))));
    auto combined = duck::combineUnits(std::move(units));
    check(duck::sourcePath(combined[1].name.source) == "helper.dk",
          "combining lost source identity");
    // Worker threads read the source table without a lock, so it must not
    // grow while they run: a known path still resolves, a new one throws.
    duck::freezeSources(true);
    check(duck::registerSource("helper.dk") == combined[1].name.source,
          "a frozen source table must still find known paths");
    bool frozenRejected = false;
    try {
      duck::registerSource("never-seen.dk");
    } catch (const std::logic_error &) {
      frozenRejected = true;
    }
    duck::freezeSources(false);
    check(frozenRejected, "registering a new path in a frozen source table must throw");
    check(duck::compile(combined) ==
              duck::compile(duck::parse(duck::lex(
                  "Main() { Print(Helper()) }\nint Helper() { return 4 }"))),
          "unit boundaries changed IR");
    rejects([] { duck::lex("\n/* broken", duck::registerSource("lexical.dk")); }, "lexical.dk:2:1:");
    rejects([] { duck::parse(duck::lex("\nMain() {", duck::registerSource("syntax.dk"))); },
            "syntax.dk:2:");

    const std::string source = R"(
Main() { Print(Even(4))
    Alpha()
    Beta() }
bool Even(int n) { if n == 0 { return true } else { return Odd(n - 1) } }
bool Odd(int n) { if n == 0 { return false } else { return Even(n - 1) } }
Alpha() { Print("alpha") }
Beta() { Print("beta") }
double Scale(double n) { return n + 0.5 }
Numbers() { double n = 1.25
    Print(Scale(n))
    Print(Scale(2)) }
int Assigned(bool b) { int n
    if b { n = 1 } else { n = 2 }
    return n }
int PostLoop() { int n
    do { n = 4 } while false
    return n }
int PostReturn() { do { return 3 } while false }
Utility #{ int Identity(int n) { return n } }
int Qualified() { return Utility.Identity(6) }
long Large() { return 5000000000 }
int FloorCast(double n) { return (int)n }
int8 Small(int8 n) { n++
    return n }
short SmallFloor(double n) { return (int16)n }
int8 SmallMinimum() { return -128 }
short SmallSum(int8 n, short m) { return n + m }
uint64 UnsignedMaximum() { return 18446744073709551615 }
uint64 UnsignedDivide(uint64 n) { return n / (uint64)3 }
long Mixed(uint32 n, int m) { return n + m }
byte UnsignedFloor(double n) { return (uint8)n }
uint64 Hexadecimal() { return 0xFFFFFFFFFFFFFFFF }
long BinaryMinimum() { return -0b1000000000000000000000000000000000000000000000000000000000000000 }
uint64 Bitwise(uint64 n) { return ~(n ^ (uint64)0xFF) }
byte Shift(byte n, long count) { n <<= count
    return n >> count }
int BitwiseConditional(bool ready) { return ready ? (1 | 2) | 4 | 8 }
)";
    const auto program = duck::parse(duck::lex(source));
    const auto symbols = duck::collectSymbols(program);
    std::vector<std::future<duck::FunctionAnalysis>> analysisJobs;
    for (size_t i = 0; i < program.size(); ++i)
      analysisJobs.push_back(std::async(std::launch::async, [&, i] {
        return duck::analyzeFunction(program[i], symbols);
      }));
    std::vector<duck::FunctionAnalysis> analyses;
    for (auto &job : analysisJobs)
      analyses.push_back(job.get());
    std::vector<std::future<duck::FunctionIR>> loweringJobs;
    // Deliberately submit in reverse source order; collect in source order.
    for (size_t i = program.size(); i > 0; --i)
      loweringJobs.push_back(std::async(std::launch::async, [&, i] {
        return duck::lowerFunction(program[i - 1], symbols, analyses[i - 1]);
      }));
    std::vector<duck::FunctionIR> fragments(program.size());
    for (size_t i = 0; i < loweringJobs.size(); ++i)
      fragments[program.size() - 1 - i] = loweringJobs[i].get();
    const auto parallel = duck::assembleModule(fragments);
    check(parallel == duck::compile(program),
          "concurrent stages changed generated IR");
    check(fragments[3].globals.find("@str.Alpha.0") != std::string::npos &&
              fragments[4].globals.find("@str.Beta.0") != std::string::npos,
          "function-local constants need distinct symbols");
    check(duck::compile(program) == parallel,
          "repeated compilation leaked state");

    auto native = duck::parse(duck::lex(
        "extern \"C\" int Absolute(int value) = \"abs\"\n"
        "Main() { Print(Absolute(-7)) }", duck::registerSource("native.dk")));
    const auto nativeSymbols = duck::collectSymbols(native);
    auto nativeAnalysis = duck::analyzeFunction(native.front(), nativeSymbols);
    auto nativeFragment = duck::lowerFunction(native.front(), nativeSymbols, nativeAnalysis);
    check(nativeFragment.definition.empty() && nativeFragment.globals.empty(),
          "native declarations must not lower to Duck definitions");
    auto nativeIR = duck::compile(native);
    check(nativeIR.find("declare i32 @abs(i32)") != std::string::npos &&
              nativeIR.find("call i32 @abs(i32 -7)") != std::string::npos &&
              nativeIR.find("@duck.Absolute") == std::string::npos,
          "native symbol alias did not survive compilation stages");

    auto compileSource = [&source] {
      return duck::compile(duck::parse(duck::lex(source)));
    };
    auto first = std::async(std::launch::async, compileSource);
    auto second = std::async(std::launch::async, compileSource);
    check(first.get() == parallel && second.get() == parallel,
          "independent source pipelines changed generated IR");
    // Effect classification: only value-only call groups with no external
    // effects may run as tasks; one unknown callee taints its callers.
    auto effects = duck::parse(duck::lex(R"(
int Pure(int n) { return Helper(n) * 2 }
int Helper(int n) { if n < 1 { return 0 }
    return Pure(n - 1) + 1 }
int Prints(int n) { Print(n)
    return n }
int Tainted(int n) { return Prints(n) }
extern "C" int Absolute(int value) = "abs"
int Native(int n) { return Absolute(n) }
int Pointer(int* p) { return 1 }
string Text(int n) { return "x" }
int Local(int n) { string s = "x"
    return n }
Counter { int Value
    int Get() { return Value } }
Main() {
    a : Pure(1)
    b : Pure(2)
    c : Tainted(3)
    d : Pure(4)
    Print(a + b + c + d)
    e : Pure(5)
    Print(e)
    { f : Pure(6)
      g : Pure(7) }
}
)", duck::registerSource("effects.dk")));
    const auto effectSymbols = duck::collectSymbols(effects);
    std::vector<duck::FunctionAnalysis> effectAnalyses;
    for (const auto &f : effects) effectAnalyses.push_back(duck::analyzeFunction(f, effectSymbols));
    const auto summaries = duck::summarizeEffects(effects, effectAnalyses, effectSymbols);
    check(summaries.at("Pure").threadSafe && summaries.at("Helper").threadSafe && summaries.at("Pure").reads.empty() &&
              summaries.at("Pure").writes.empty() && !summaries.at("Pure").unknown,
          "a recursive group of pure functions must be thread safe with no effects");
    check(summaries.at("Prints").external && summaries.at("Tainted").external, "Print must taint its callers");
    check(summaries.at("Native").unknown && !summaries.at("Native").threadSafe, "a native callee must make effects unknown");
    check(!summaries.at("Pointer").threadSafe && !summaries.at("Text").threadSafe && !summaries.at("Local").threadSafe,
          "text and pointers must stay on the calling thread");
    size_t mainIndex = 0;
    while (effects[mainIndex].name.text != duck::Tok::Main) ++mainIndex;
    auto &mainAnalysis = effectAnalyses[mainIndex];
    duck::scheduleTasks(effects, mainIndex, summaries, effectSymbols, effectAnalyses);
    const auto &body = effects[mainIndex].body;
    // a: next statement is independent. b: next calls Tainted, a barrier.
    // c: unknown effects. d, e: joined immediately by Print. f: g follows.
    check(mainAnalysis.taskSpawns.count(body[0].get()) && !mainAnalysis.taskSpawns.count(body[1].get()) &&
              !mainAnalysis.taskSpawns.count(body[2].get()) && !mainAnalysis.taskSpawns.count(body[3].get()) &&
              !mainAnalysis.taskSpawns.count(body[5].get()),
          "unexpected task spawns");
    check(mainAnalysis.taskBarriers.count(body[2].get()) && mainAnalysis.taskBarriers.count(body[4].get()) &&
              !mainAnalysis.taskBarriers.count(body[1].get()),
          "unexpected task barriers");
    check(mainAnalysis.taskSpawns.count(body[7]->body[0].get()) &&
              !mainAnalysis.taskSpawns.count(body[7]->body[1].get()),
          "nested statement lists must schedule their own tasks");
    const auto effectsIR = duck::compile(effects);
    check(effectsIR == duck::compile(effects) &&
              effectsIR.find("@duck.task.Main.0") != std::string::npos &&
              duck::compile(effects, false).find("duck.task") == std::string::npos,
          "task lowering must be deterministic and disabled by sequential compilation");
    {
      // Effects reach the caller's own resources through parameters, recursive
      // groups share their summary, and only conflicting work waits.
      auto program = duck::parse(duck::lex(R"(
Pair { int A
    int B
    FillA(int n) { for i : 0...n { A += i } }
    FillB(int n) { for i : 0...n { B += i } }
    int ReadA() { return A }
}
Game #{ int Score = 0 }
BumpScore(int n) { for i : 0...n { Game.Score += i } }
int Down(int& x, int n) { if n < 1 { return x }
    return Up(x, n - 1) }
int Up(int& x, int n) { x++
    return Down(x, n) }
int Sized(int []& items) { int t = 0
    for v : items { t += v }
    return t }
Main() {
    Pair p()
    Pair q()
    p.FillA(5000)
    p.FillB(5000)
    q.FillA(5000)
    x : p.ReadA()
    Print(x)
    int [2*] small
    int [*] large
    a : Sized(small)
    b : Sized(large)
    c : Sized(large)
    Print(a + b + c)
}
)", duck::registerSource("conflicts.dk")));
      const auto symbols = duck::collectSymbols(program);
      std::vector<duck::FunctionAnalysis> analyses;
      for (const auto &f : program) analyses.push_back(duck::analyzeFunction(f, symbols));
      const auto table = duck::summarizeEffects(program, analyses, symbols);
      check(table.at("Pair.$FillA").writes.size() == 1 && table.at("Pair.$FillA").writes.begin()->kind == duck::Resource::Parameter &&
                table.at("Pair.$FillA").writes.begin()->path == std::vector<size_t>{0},
            "a field write must be summarized against the receiver");
      check(table.at("BumpScore").writes.begin()->kind == duck::Resource::Static && table.at("BumpScore").threadSafe,
            "a static write must be named in the summary");
      check(table.at("Down").writes.size() == 1 && table.at("Up").writes.size() == 1 && table.at("Down").reads.size() == 1,
            "a recursive group must share its effects");
      size_t main = 0;
      while (program[main].name.text != duck::Tok::Main) ++main;
      duck::scheduleTasks(program, main, table, symbols, analyses);
      const auto &analysis = analyses[main];
      const auto &body = program[main].body;
      check(analysis.taskSpawns.count(body[2].get()) && analysis.taskSpawns.count(body[3].get()),
            "disjoint fields must run as separate tasks");
      check(analysis.taskConflicts.at(body[5].get()).count(body[2].get()) &&
                !analysis.taskConflicts.at(body[5].get()).count(body[3].get()) &&
                !analysis.taskConflicts.at(body[5].get()).count(body[4].get()),
            "a read must wait only for the earlier writes it overlaps");
      check(!analysis.taskSpawns.count(body[9].get()) && analysis.taskSpawns.count(body[10].get()),
            "the cost model must follow the size hint of the array passed in");
    }
    {
      // The reference arguments may name each other or the static. There is
      // no way to tell inside these functions, so the calls must stay ordered.
      auto program = duck::parse(duck::lex(R"(
State #{ int Count = 0 }
Add(int& n) { for i : 1...5000 { n++ } }
ViaRefs(int& a, int& b) { Add(a)
    Add(b) }
ViaStatic(int& a) { Add(a)
    Add(State.Count) }
Main() { ViaRefs(State.Count, State.Count)
    ViaStatic(State.Count) }
)", duck::registerSource("aliases.dk")));
      const auto module = duck::checkModule(program, {}, {});
      for (size_t i = 0; i < program.size(); ++i)
        if (program[i].name.text.str() == "ViaRefs" || program[i].name.text.str() == "ViaStatic")
          check(module->analyses[i].taskSpawns.empty(), "potentially aliased writes may not overlap");
    }
    {
      // An imported function can release an object currently in use by
      // Main. A local wrapper must not hide that fact from pin elimination.
      auto imported = duck::parse(duck::lex("int Foreign() { return 1 }", duck::registerSource("library.dk")));
      auto program = duck::parse(duck::lex(R"(
int Wrapper() { return Relay() }
int Relay() { return Foreign() }
Constructed { int Value
    Constructed() { Value = Foreign() } }
int Defaults() { Constructed item
    return item.Value }
int Pure() { return 1 }
Main() { Print(Wrapper() + Defaults() + Pure()) }
)", duck::registerSource("wrapper.dk")));
      const auto module = duck::checkModule(program, imported, {});
      for (size_t i = 0; i < program.size(); ++i) {
        const auto &analysis = module->analyses[i];
        for (const auto &[call, target] : analysis.callTargets)
          check(bool(analysis.releaseFreeCalls.count(call)) == (target == "Pure"),
                "release safety must propagate through wrappers around imports");
      }
    }
    {
      // A repeated diamond takes billions of visits if the cost model
      // expands every path. Long chains must not use the native call stack.
      std::string source = "Main() { a : Chain0()\n b : Diamond0()\n c : Diamond0()\n Print(a + b + c) }\n";
      for (int i = 0; i < 1200; ++i)
        source += "int Chain" + std::to_string(i) + "() { return Chain" + std::to_string(i + 1) + "() }\n";
      source += "int Chain1200() { return 1 }\n";
      for (int i = 0; i < 32; ++i) {
        const auto call = "Diamond" + std::to_string(i + 1) + "()";
        source += "int Diamond" + std::to_string(i) + "() { return " + call + " + " + call + " }\n";
      }
      source += "int Diamond32() { return 1 }\n";
      auto program = duck::parse(duck::lex(source, duck::registerSource("cost.dk")));
      const auto module = duck::checkModule(program, {}, {});
      check(module->analyses.front().taskSpawns.size() == 2,
            "a long pure call chain and a repeated diamond should clear the task threshold");
    }
    {
      // Exercise more than one batch of parallel effect walkers and the
      // parallel scheduling path. The resulting IR must be byte-identical.
      std::string source = "Main() { Job0() }\n";
      for (int i = 0; i < 40; ++i) {
        const auto id = std::to_string(i);
        source += "Work" + id + "(int& n) { for j : 0...2000 { n += j } }\n";
        source += "Job" + id + "() { int x = 1\n int y = 2\n Work" + id + "(x)\n Work" + id + "(y)\n Print(x + y) }\n";
      }
      auto program = duck::parse(duck::lex(source, duck::registerSource("batches.dk")));
      duck::CheckOptions options;
      options.workers = 1;
      const auto serial = duck::checkModule(program, {}, options);
      const auto ir = duck::generateModule(program, *serial, options);
      options.workers = 4;
      const auto parallel = duck::checkModule(program, {}, options);
      check(ir.find("@duck.task.Job0.") != std::string::npos && ir == duck::generateModule(program, *parallel, options),
            "effect summary batches or scheduling changed generated IR");
    }
    {
      auto program = duck::parse(duck::lex(R"(
Probe { int Datum = 7 }
@{
    Total: Left + Right
    Left: Middle
    Right: Last
    Middle: Last
    Last: Datum
}
Main() { Probe p()
    int total = p.Total
    Print(total) }
)", duck::registerSource("getter-order.dk")));
      check(!duck::compile(program).empty(), "a forward getter may depend on several other inferred getters");
    }
    {
      // The first probe of Lend stops at the local declaration. Once the
      // forwarding chain settles, it must reach the lending return too.
      auto program = duck::parse(duck::lex(R"(
Item { int Value = 7 }
Item* Lend() { item :: Relay()
    return item }
Item* Relay() { return Forward() }
Item* Forward() { return Make() }
Item* Make() { Item* result()
    return ::result }
Main() { owner :: Relay()
    Print(owner.Value) }
)", duck::registerSource("return-order.dk")));
      const auto module = duck::checkModule(program, {}, {});
      check(module->symbols.at("Relay").owns && module->symbols.at("Lend").lends && !module->symbols.at("Lend").owns,
            "return roles must propagate through forward calls and blocked declarations");
    }
    std::cout << "Compiler stages passed\n";
    return 0;
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
