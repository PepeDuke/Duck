#include "Pipeline.h"

namespace duck {
namespace {
std::string constant(const std::string &symbol, const std::string &value) {
  const char *hex = "0123456789ABCDEF";
  std::string escaped;

  for (unsigned char c : value) {
    escaped += '\\';
    escaped += hex[c >> 4];
    escaped += hex[c & 15];
  }

  return symbol + " = private unnamed_addr constant [" + std::to_string(value.size() + 1) + " x i8] c\"" + escaped +
         "\\00\"\n";
}
} // namespace
// The runner replaces Main as the executable's entry, so a test build shares
// no entry path with the program. Arguments starting with '-' are options; any
// other argument is a filter, and a test runs when its name contains a filter.
//
// --timing adds a line `TIME <nanoseconds> <name>` after each test's result,
// measured around the test body on a monotonic clock.
// --case <name> runs a single exact test case.
// --worker reads one exact test name per line from stdin, runs each test, and
// writes `@@DUCK_DONE <status> <nanoseconds>\n` after each case until EOF.
//
// Exit status: 0 when every selected test passed, 1 when any failed, and 2 for
// bad usage or filters that select nothing. A trapping test ends the process
// with the platform's own status; its RUN line is already flushed.
std::string testRunnerIR(const std::vector<TestCaseInfo> &tests,
                         const std::vector<TestSuiteHooks> &suites,
                         const std::set<std::string> &nativeSymbols, Target target) {
  std::string ir;
  const std::pair<const char *, const char *> imports[] = {{"strcmp", "declare i32 @strcmp(ptr, ptr)\n"},
                                                           {"strstr", "declare ptr @strstr(ptr, ptr)\n"},
                                                           {"getchar", "declare i32 @getchar()\n"}};

  for (const auto &[symbol, declaration] : imports)
    if (!nativeSymbols.count(symbol)) ir += declaration;

  // Windows reads the performance counter, other systems the monotonic clock.
  if (target == Target::Windows) {
    const std::pair<const char *, const char *> clocks[] = {
        {"QueryPerformanceCounter", "declare i32 @QueryPerformanceCounter(ptr)\n"},
        {"QueryPerformanceFrequency", "declare i32 @QueryPerformanceFrequency(ptr)\n"}};

    for (const auto &[symbol, declaration] : clocks)
      if (!nativeSymbols.count(symbol)) ir += declaration;

    ir += R"IR(
define internal i64 @duck$test.now() {
entry:
  %ticks = alloca i64
  %rate = alloca i64
  call i32 @QueryPerformanceCounter(ptr %ticks)
  call i32 @QueryPerformanceFrequency(ptr %rate)
  %count = load i64, ptr %ticks
  %frequency = load i64, ptr %rate
  %seconds = sdiv i64 %count, %frequency
  %rest = srem i64 %count, %frequency
  %whole = mul i64 %seconds, 1000000000
  %scaled = mul i64 %rest, 1000000000
  %part = sdiv i64 %scaled, %frequency
  %nanos = add i64 %whole, %part
  ret i64 %nanos
}
)IR";
  } else {
    if (!nativeSymbols.count("clock_gettime")) ir += "declare i32 @clock_gettime(i32, ptr)\n";

    ir += R"IR(
define internal i64 @duck$test.now() {
entry:
  %time = alloca { i64, i64 }
  call i32 @clock_gettime(i32 1, ptr %time)
  %secondsSlot = getelementptr { i64, i64 }, ptr %time, i32 0, i32 0
  %nanosSlot = getelementptr { i64, i64 }, ptr %time, i32 0, i32 1
  %seconds = load i64, ptr %secondsSlot
  %rest = load i64, ptr %nanosSlot
  %whole = mul i64 %seconds, 1000000000
  %nanos = add i64 %whole, %rest
  ret i64 %nanos
}
)IR";
  }

  ir += "@duck$test.failed = internal global i1 false\n";
  ir += constant("@duck$test.case", "--case");
  ir += constant("@duck$test.workerFlag", "--worker");
  ir += constant("@duck$test.list", "--list");
  ir += constant("@duck$test.timing", "--timing");
  ir += constant("@duck$test.time", "TIME %lld %s\n");
  ir += constant("@duck$test.done", "@@DUCK_DONE %d %lld\n");
  ir += constant("@duck$test.usage", "usage: <test program> [--list | --timing | --worker] [name-filter ...]\n");
  ir += constant("@duck$test.none", "no test matches the filter\n");
  ir += constant("@duck$test.line", "%s\n");
  ir += constant("@duck$test.run", "RUN  %s\n");
  ir += constant("@duck$test.pass", "PASS %s\n");
  ir += constant("@duck$test.fail", "FAIL %s\n");
  ir += constant("@duck$test.summary", "%d passed, %d failed, %d total\n");

  const auto count = std::to_string(tests.size());
  std::string names, bodies, caseSuites;
  for (size_t i = 0; i < tests.size(); ++i) {
    const auto symbol = "@duck$test.name." + std::to_string(i);
    ir += constant(symbol, tests[i].name);
    names += (i ? ", ptr " : "ptr ") + symbol;
    bodies += (i ? ", ptr " : "ptr ") + tests[i].symbol;
    caseSuites += (i ? ", i32 " : "i32 ") + std::to_string(tests[i].suite);
  }

  const auto table = "[" + count + " x ptr]";
  const auto suiteIndexTable = "[" + count + " x i32]";
  ir += "@duck$test.names = internal constant " + table + " " + (tests.empty() ? "zeroinitializer" : "[" + names + "]") + "\n";
  ir += "@duck$test.bodies = internal constant " + table + " " + (tests.empty() ? "zeroinitializer" : "[" + bodies + "]") + "\n";
  ir += "@duck$test.caseSuites = internal constant " + suiteIndexTable + " " +
        (tests.empty() ? "zeroinitializer" : "[" + caseSuites + "]") + "\n";

  // Emit container-level SetupOnce/TeardownOnce tables and helpers.
  if (suites.empty() || tests.empty()) {
    ir += R"IR(
define internal i1 @duck$test.ensureSuite(i32 %index) {
entry:
  ret i1 true
}
define internal void @duck$test.teardownSuites() {
entry:
  ret void
}
)IR";
  } else {
    const auto suiteCount = std::to_string(suites.size());
    const auto suitePtrTable = "[" + suiteCount + " x ptr]";
    const auto suiteStateTable = "[" + suiteCount + " x i8]";
    std::string setups, teardowns;
    for (size_t i = 0; i < suites.size(); ++i) {
      setups += (i ? ", ptr " : "ptr ") + (suites[i].setupSymbol.empty() ? std::string("null") : suites[i].setupSymbol);
      teardowns += (i ? ", ptr " : "ptr ") + (suites[i].teardownSymbol.empty() ? std::string("null") : suites[i].teardownSymbol);
    }
    ir += "@duck$test.suiteStates = internal global " + suiteStateTable + " zeroinitializer\n";
    ir += "@duck$test.suiteSetups = internal constant " + suitePtrTable + " [" + setups + "]\n";
    ir += "@duck$test.suiteTeardowns = internal constant " + suitePtrTable + " [" + teardowns + "]\n";

    std::string suiteIR = R"IR(
define internal i1 @duck$test.ensureSuite(i32 %index) {
entry:
  %suiteSlot = getelementptr CASE_SUITES_TABLE, ptr @duck$test.caseSuites, i32 0, i32 %index
  %suite = load i32, ptr %suiteSlot
  %hasSuite = icmp sge i32 %suite, 0
  br i1 %hasSuite, label %checkState, label %ok
checkState:
  %stateSlot = getelementptr SUITE_STATE_TABLE, ptr @duck$test.suiteStates, i32 0, i32 %suite
  %state = load i8, ptr %stateSlot
  %isOk = icmp eq i8 %state, 1
  br i1 %isOk, label %ok, label %checkFailed
checkFailed:
  %isFailed = icmp eq i8 %state, 2
  br i1 %isFailed, label %bad, label %runSetup
runSetup:
  %setupSlot = getelementptr SUITE_PTR_TABLE, ptr @duck$test.suiteSetups, i32 0, i32 %suite
  %setup = load ptr, ptr %setupSlot
  %hasSetup = icmp ne ptr %setup, null
  br i1 %hasSetup, label %callSetup, label %markOk
callSetup:
  store i1 false, ptr @duck$test.failed
  call void %setup()
  %setupFailed = load i1, ptr @duck$test.failed
  %newState = select i1 %setupFailed, i8 2, i8 1
  store i8 %newState, ptr %stateSlot
  %ready = xor i1 %setupFailed, true
  ret i1 %ready
markOk:
  store i8 1, ptr %stateSlot
  ret i1 true
ok:
  ret i1 true
bad:
  ret i1 false
}

define internal void @duck$test.teardownSuites() {
entry:
  br label %loop
loop:
  %s = phi i32 [ 0, %entry ], [ %next, %advance ]
  %more = icmp ult i32 %s, SUITE_COUNT
  br i1 %more, label %check, label %done
check:
  %stateSlot = getelementptr SUITE_STATE_TABLE, ptr @duck$test.suiteStates, i32 0, i32 %s
  %state = load i8, ptr %stateSlot
  %ran = icmp ne i8 %state, 0
  br i1 %ran, label %checkTeardown, label %advance
checkTeardown:
  %tdSlot = getelementptr SUITE_PTR_TABLE, ptr @duck$test.suiteTeardowns, i32 0, i32 %s
  %td = load ptr, ptr %tdSlot
  %hasTd = icmp ne ptr %td, null
  br i1 %hasTd, label %callTd, label %advance
callTd:
  call void %td()
  br label %advance
advance:
  %next = add i32 %s, 1
  br label %loop
done:
  ret void
}
)IR";
    const auto replaceIn = [](std::string &s, const std::string &token, const std::string &value) {
      for (size_t at = s.find(token); at != std::string::npos; at = s.find(token, at + value.size()))
        s.replace(at, token.size(), value);
    };
    replaceIn(suiteIR, "CASE_SUITES_TABLE", suiteIndexTable);
    replaceIn(suiteIR, "SUITE_STATE_TABLE", suiteStateTable);
    replaceIn(suiteIR, "SUITE_PTR_TABLE", suitePtrTable);
    replaceIn(suiteIR, "SUITE_COUNT", suiteCount);
    ir += suiteIR;
  }

  // Runs test `index`, storing elapsed nanoseconds in `elapsedOut` and returning true if failed.
  if (tests.empty()) {
    ir += R"IR(
define internal i1 @duck$test.runOne(i32 %index, ptr %elapsedOut) {
entry:
  store i64 0, ptr %elapsedOut
  ret i1 true
}
)IR";
  } else {
    ir += R"IR(
define internal i1 @duck$test.runOne(i32 %index, ptr %elapsedOut) {
entry:
  %nameSlot = getelementptr TABLE, ptr @duck$test.names, i32 0, i32 %index
  %name = load ptr, ptr %nameSlot
  call i32 (ptr, ...) @printf(ptr @duck$test.run, ptr %name)
  call i32 @fflush(ptr null)
  %ready = call i1 @duck$test.ensureSuite(i32 %index)
  br i1 %ready, label %exec, label %setupFailed
setupFailed:
  store i64 0, ptr %elapsedOut
  call i32 (ptr, ...) @printf(ptr @duck$test.fail, ptr %name)
  ret i1 true
exec:
  store i1 false, ptr @duck$test.failed
  %bodySlot = getelementptr TABLE, ptr @duck$test.bodies, i32 0, i32 %index
  %test = load ptr, ptr %bodySlot
  %started = call i64 @duck$test.now()
  call void %test()
  %stopped = call i64 @duck$test.now()
  %elapsed = sub i64 %stopped, %started
  store i64 %elapsed, ptr %elapsedOut
  %didFail = load i1, ptr @duck$test.failed
  br i1 %didFail, label %onFail, label %onPass
onFail:
  call i32 (ptr, ...) @printf(ptr @duck$test.fail, ptr %name)
  ret i1 true
onPass:
  call i32 (ptr, ...) @printf(ptr @duck$test.pass, ptr %name)
  ret i1 false
}
)IR";
  }

  ir += R"IR(
define internal void @duck$test.worker() {
entry:
  %buf = alloca [4096 x i8]
  %elapsed = alloca i64
  br label %nextLine
nextLine:
  br label %readChar
readChar:
  %len = phi i32 [ 0, %nextLine ], [ %lenNext, %storeChar ], [ %len, %skipCr ], [ %len, %overflow ]
  %ch = call i32 @getchar()
  %isEof = icmp slt i32 %ch, 0
  br i1 %isEof, label %onEof, label %checkNl
checkNl:
  %isNl = icmp eq i32 %ch, 10
  br i1 %isNl, label %finishLine, label %checkCr
checkCr:
  %isCr = icmp eq i32 %ch, 13
  br i1 %isCr, label %skipCr, label %checkCap
skipCr:
  br label %readChar
checkCap:
  %hasRoom = icmp slt i32 %len, 4095
  br i1 %hasRoom, label %storeChar, label %overflow
storeChar:
  %byte = trunc i32 %ch to i8
  %slot = getelementptr [4096 x i8], ptr %buf, i32 0, i32 %len
  store i8 %byte, ptr %slot
  %lenNext = add i32 %len, 1
  br label %readChar
overflow:
  br label %readChar
onEof:
  %emptyEof = icmp eq i32 %len, 0
  br i1 %emptyEof, label %exitWorker, label %finishLine
finishLine:
  %eofAfter = phi i1 [ false, %checkNl ], [ true, %onEof ]
  %emptyLine = icmp eq i32 %len, 0
  br i1 %emptyLine, label %nextLine, label %terminate
terminate:
  %endSlot = getelementptr [4096 x i8], ptr %buf, i32 0, i32 %len
  store i8 0, ptr %endSlot
  br label %findLoop
findLoop:
  %i = phi i32 [ 0, %terminate ], [ %iNext, %findNext ]
  %more = icmp ult i32 %i, COUNT
  br i1 %more, label %findCheck, label %notFound
findCheck:
  %nameSlot = getelementptr TABLE, ptr @duck$test.names, i32 0, i32 %i
  %name = load ptr, ptr %nameSlot
  %cmp = call i32 @strcmp(ptr %name, ptr %buf)
  %same = icmp eq i32 %cmp, 0
  br i1 %same, label %found, label %findNext
findNext:
  %iNext = add i32 %i, 1
  br label %findLoop
found:
  %didFail = call i1 @duck$test.runOne(i32 %i, ptr %elapsed)
  %status = zext i1 %didFail to i32
  %ns = load i64, ptr %elapsed
  call i32 (ptr, ...) @printf(ptr @duck$test.done, i32 %status, i64 %ns)
  call i32 @fflush(ptr null)
  br i1 %eofAfter, label %exitWorker, label %nextLine
notFound:
  call i32 (ptr, ...) @printf(ptr @duck$test.done, i32 2, i64 0)
  call i32 @fflush(ptr null)
  br i1 %eofAfter, label %exitWorker, label %nextLine
exitWorker:
  ret void
}

define internal i32 @duck$test.mode(i32 %argc, ptr %argv) {
entry:
  br label %next
next:
  %i = phi i32 [ 1, %entry ], [ %following, %filter ], [ %following, %listing ], [ %following, %timed ]
  %mode = phi i32 [ 0, %entry ], [ %mode, %filter ], [ 1, %listing ], [ 3, %timed ]
  %more = icmp slt i32 %i, %argc
  br i1 %more, label %read, label %done
read:
  %slot = getelementptr ptr, ptr %argv, i32 %i
  %argument = load ptr, ptr %slot
  %following = add i32 %i, 1
  %first = load i8, ptr %argument
  %isFilter = icmp ne i8 %first, 45
  br i1 %isFilter, label %filter, label %option
filter:
  br label %next
option:
  %compared = call i32 @strcmp(ptr %argument, ptr @duck$test.list)
  %isList = icmp eq i32 %compared, 0
  br i1 %isList, label %listing, label %timingOption
timingOption:
  %comparedTiming = call i32 @strcmp(ptr %argument, ptr @duck$test.timing)
  %isTiming = icmp eq i32 %comparedTiming, 0
  br i1 %isTiming, label %timed, label %bad
listing:
  br label %next
timed:
  br label %next
bad:
  ret i32 2
done:
  ret i32 %mode
}

define internal i1 @duck$test.selected(ptr %name, i32 %argc, ptr %argv) {
entry:
  br label %next
next:
  %i = phi i32 [ 1, %entry ], [ %following, %read ]
  %filtered = phi i1 [ false, %entry ], [ %filteredNext, %read ]
  %more = icmp slt i32 %i, %argc
  br i1 %more, label %examine, label %done
examine:
  %slot = getelementptr ptr, ptr %argv, i32 %i
  %argument = load ptr, ptr %slot
  %following = add i32 %i, 1
  %first = load i8, ptr %argument
  %isFilter = icmp ne i8 %first, 45
  %found = call ptr @strstr(ptr %name, ptr %argument)
  %contains = icmp ne ptr %found, null
  %hit = and i1 %isFilter, %contains
  br i1 %hit, label %yes, label %read
read:
  %filteredNext = or i1 %filtered, %isFilter
  br label %next
yes:
  ret i1 true
done:
  %all = xor i1 %filtered, true
  ret i1 %all
}

define i32 @main(i32 %argc, ptr %argv) {
entry:
  store ptr @duck$thread.main, ptr @duck$thread.self
  %index = alloca i32
  %selected = alloca i32
  %passed = alloca i32
  %failed = alloca i32
  %elapsed = alloca i64
  store i32 0, ptr %index
  store i32 0, ptr %selected
  store i32 0, ptr %passed
  store i32 0, ptr %failed
  %isTwo = icmp eq i32 %argc, 2
  br i1 %isTwo, label %checkWorker, label %checkPair
checkWorker:
  %wSlot = getelementptr ptr, ptr %argv, i32 1
  %wArg = load ptr, ptr %wSlot
  %wCmp = call i32 @strcmp(ptr %wArg, ptr @duck$test.workerFlag)
  %isWorker = icmp eq i32 %wCmp, 0
  br i1 %isWorker, label %runWorker, label %options
runWorker:
  call void @duck$test.worker()
  call void @duck$test.teardownSuites()
  ret i32 0
checkPair:
  ; Workers select one exact name, even when another test has it as a prefix.
  %pair = icmp eq i32 %argc, 3
  br i1 %pair, label %checkCase, label %options
checkCase:
  %firstSlot = getelementptr ptr, ptr %argv, i32 1
  %firstArg = load ptr, ptr %firstSlot
  %caseCmp = call i32 @strcmp(ptr %firstArg, ptr @duck$test.case)
  %isCase = icmp eq i32 %caseCmp, 0
  br i1 %isCase, label %single, label %options
single:
  %targetSlot = getelementptr ptr, ptr %argv, i32 2
  %target = load ptr, ptr %targetSlot
  br label %dispatch
options:
  %parsed = call i32 @duck$test.mode(i32 %argc, ptr %argv)
  br label %dispatch
dispatch:
  %mode = phi i32 [ 4, %single ], [ %parsed, %options ]
  %exactName = phi ptr [ %target, %single ], [ null, %options ]
  %exact = icmp eq i32 %mode, 4
  %badUsage = icmp eq i32 %mode, 2
  br i1 %badUsage, label %usage, label %start
usage:
  call i32 (ptr, ...) @printf(ptr @duck$test.usage)
  ret i32 2
start:
  %listing = icmp eq i32 %mode, 1
  %timing = icmp eq i32 %mode, 3
  br label %loop
loop:
  %current = load i32, ptr %index
  %more = icmp ult i32 %current, COUNT
  br i1 %more, label %body, label %finish
body:
  %nameSlot = getelementptr TABLE, ptr @duck$test.names, i32 0, i32 %current
  %name = load ptr, ptr %nameSlot
  br i1 %exact, label %matchCase, label %matchFilters
matchCase:
  %cmp = call i32 @strcmp(ptr %name, ptr %exactName)
  %same = icmp eq i32 %cmp, 0
  br i1 %same, label %act, label %advance
matchFilters:
  %chosen = call i1 @duck$test.selected(ptr %name, i32 %argc, ptr %argv)
  br i1 %chosen, label %act, label %advance
act:
  %selectedCount = load i32, ptr %selected
  %selectedNext = add i32 %selectedCount, 1
  store i32 %selectedNext, ptr %selected
  br i1 %listing, label %print, label %run
print:
  call i32 (ptr, ...) @printf(ptr @duck$test.line, ptr %name)
  br label %advance
run:
  %didFail = call i1 @duck$test.runOne(i32 %current, ptr %elapsed)
  br i1 %didFail, label %onFail, label %onPass
onFail:
  %failedCount = load i32, ptr %failed
  %failedNext = add i32 %failedCount, 1
  store i32 %failedNext, ptr %failed
  br label %afterRun
onPass:
  %passedCount = load i32, ptr %passed
  %passedNext = add i32 %passedCount, 1
  store i32 %passedNext, ptr %passed
  br label %afterRun
afterRun:
  br i1 %timing, label %reportTime, label %advance
reportTime:
  %elapsedVal = load i64, ptr %elapsed
  call i32 (ptr, ...) @printf(ptr @duck$test.time, i64 %elapsedVal, ptr %name)
  br label %advance
advance:
  %following = add i32 %current, 1
  store i32 %following, ptr %index
  br label %loop
finish:
  %total = load i32, ptr %selected
  %none = icmp eq i32 %total, 0
  %hasOption = icmp ne i32 %mode, 0
  %optionCount = select i1 %hasOption, i32 2, i32 1
  %hasFilter = icmp sgt i32 %argc, %optionCount
  %unmatched = and i1 %none, %hasFilter
  br i1 %unmatched, label %noMatch, label %report
noMatch:
  call i32 (ptr, ...) @printf(ptr @duck$test.none)
  ret i32 2
report:
  br i1 %listing, label %listed, label %summary
listed:
  ret i32 0
summary:
  %passes = load i32, ptr %passed
  %failures = load i32, ptr %failed
  br i1 %exact, label %statusCode, label %printSummary
printSummary:
  call i32 (ptr, ...) @printf(ptr @duck$test.summary, i32 %passes, i32 %failures, i32 %total)
  call i32 @fflush(ptr null)
  br label %statusCode
statusCode:
  call void @duck$test.teardownSuites()
  %anyFailed = icmp ne i32 %failures, 0
  %status = zext i1 %anyFailed to i32
  ret i32 %status
}
)IR";
  const auto replace = [&](const std::string &token, const std::string &value) {
    for (size_t at = ir.find(token); at != std::string::npos; at = ir.find(token, at + value.size()))
      ir.replace(at, token.size(), value);
  };
  replace("COUNT", count);
  replace("TABLE", table);
  // Read by the build tool, which skips modules without tests.
  return ir + "; duck-tests: " + count + "\n";
}
} // namespace duck
