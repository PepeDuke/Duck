#include "Pipeline.h"
namespace duck {
// Calendar values have no timezone and use the proleptic Gregorian calendar.
//   char     i32           Unicode scalar value (never a surrogate)
//   date     i32           days since 0001-01-01, range [0, 3652058] (9999-12-31)
//   time     i64           nanoseconds since midnight, range [0, 86399999999999]
//   datetime {i32, i64}    the date and time fields above
// Constructors validate their fields and trap on invalid values. Like the text
// helpers, these are emitted module-local so direct duckc -> clang builds work.
// UtcNow: C11 timespec_get with TIME_UTC (1). The UCRT has it only as an inline
// over _timespec64_get; glibc and emscripten export it under its own name.
// tv_sec is 64-bit everywhere Duck runs; tv_nsec is 32-bit on Windows and 64-bit
// elsewhere, so only its low 32 bits are read, which hold all of it (it is
// below 10^9, and these targets are little-endian). If the call fails the
// buffer stays zero and the result is 1970-01-01T00:00:00.
static std::string clockIR(const std::set<std::string> &nativeSymbols, Target target) {
  const std::string symbol = target == Target::Windows ? "_timespec64_get" : "timespec_get";
  std::string ir;

  if (!nativeSymbols.count(symbol)) ir += "declare i32 @" + symbol + "(ptr, i32)\n";

  ir += R"IR(
define internal { i32, i64 } @duck.clock.utc() {
entry:
  %spec = alloca [2 x i64], align 8
  store [2 x i64] zeroinitializer, ptr %spec, align 8
  %got = call i32 @)IR" + symbol + R"IR((ptr %spec, i32 1)
  %seconds = load i64, ptr %spec, align 8
  %fractionAt = getelementptr inbounds i8, ptr %spec, i64 8
  %fraction32 = load i32, ptr %fractionAt, align 8
  %fraction = zext i32 %fraction32 to i64
  ; Floor division by a day, so a clock before 1970 still splits correctly.
  %quotient = sdiv i64 %seconds, 86400
  %remainder = srem i64 %seconds, 86400
  %negative = icmp slt i64 %remainder, 0
  %dayFix = select i1 %negative, i64 -1, i64 0
  %secondFix = select i1 %negative, i64 86400, i64 0
  %unixDay = add i64 %quotient, %dayFix
  %second = add i64 %remainder, %secondFix
  ; 1970-01-01 is day 719162 counted from 0001-01-01.
  %day64 = add i64 %unixDay, 719162
  %day = trunc i64 %day64 to i32
  %secondNanos = mul i64 %second, 1000000000
  %nanos = add i64 %secondNanos, %fraction
  %withDay = insertvalue { i32, i64 } undef, i32 %day, 0
  %result = insertvalue { i32, i64 } %withDay, i64 %nanos, 1
  ret { i32, i64 } %result
}
)IR";
  return ir;
}

// Sleep(seconds). Windows sleeps in whole milliseconds, rounded up so a sleep
// is never shorter than asked; Linux in nanoseconds, resuming after a signal
// handler (a stop request) interrupts it. Zero, negative and NaN return at
// once; anything longer than about 24 days sleeps in 24-day steps.
static std::string sleepIR(const std::set<std::string> &nativeSymbols, Target target) {
  std::string ir;

  if (target == Target::Windows) {
    if (!nativeSymbols.count("Sleep")) ir += "declare void @Sleep(i32)\n";

    return ir + R"IR(
define internal void @duck.clock.sleep(double %seconds) {
entry:
  %positive = fcmp ogt double %seconds, 0.0
  br i1 %positive, label %loop, label %done
loop:
  %left = phi double [ %seconds, %entry ], [ %rest, %step ]
  %more = fcmp ogt double %left, 0.0
  br i1 %more, label %step, label %done
step:
  %long = fcmp ogt double %left, 2073600.0
  %chunk = select i1 %long, double 2073600.0, double %left
  %millis = fmul double %chunk, 1000.0
  %negated = fneg double %millis
  %down = call double @llvm.floor.f64(double %negated)
  %up = fneg double %down
  %ms = fptoui double %up to i32
  call void @Sleep(i32 %ms)
  %rest = fsub double %left, %chunk
  br label %loop
done:
  ret void
}
)IR";
  }

  if (!nativeSymbols.count("nanosleep")) ir += "declare i32 @nanosleep(ptr, ptr)\n";

  return ir + R"IR(
define internal void @duck.clock.sleep(double %seconds) {
entry:
  %positive = fcmp ogt double %seconds, 0.0
  br i1 %positive, label %start, label %done
start:
  %ask = alloca [2 x i64], align 8
  %remaining = alloca [2 x i64], align 8
  %nanosAt = getelementptr inbounds i8, ptr %ask, i64 8
  br label %loop
loop:
  %left = phi double [ %seconds, %start ], [ %rest, %slept ]
  %more = fcmp ogt double %left, 0.0
  br i1 %more, label %step, label %done
step:
  %long = fcmp ogt double %left, 2073600.0
  %chunk = select i1 %long, double 2073600.0, double %left
  %whole = call double @llvm.floor.f64(double %chunk)
  %fraction = fsub double %chunk, %whole
  %nanosFloat = fmul double %fraction, 1.0e9
  %nanosNegated = fneg double %nanosFloat
  %nanosDown = call double @llvm.floor.f64(double %nanosNegated)
  %nanosUp = fneg double %nanosDown
  %secs = fptoui double %whole to i64
  %nanosRaw = fptoui double %nanosUp to i64
  %carry = icmp uge i64 %nanosRaw, 1000000000
  %secsFixed = add i64 %secs, 1
  %secsUsed = select i1 %carry, i64 %secsFixed, i64 %secs
  %nanosUsed = select i1 %carry, i64 0, i64 %nanosRaw
  store i64 %secsUsed, ptr %ask, align 8
  store i64 %nanosUsed, ptr %nanosAt, align 8
  br label %again
again:
  store [2 x i64] zeroinitializer, ptr %remaining, align 8
  %r = call i32 @nanosleep(ptr %ask, ptr %remaining)
  %failed = icmp ne i32 %r, 0
  %leftSeconds = load i64, ptr %remaining, align 8
  %leftNanosAt = getelementptr inbounds i8, ptr %remaining, i64 8
  %leftNanos = load i64, ptr %leftNanosAt, align 8
  %leftAny = or i64 %leftSeconds, %leftNanos
  %someLeft = icmp ne i64 %leftAny, 0
  %interrupted = and i1 %failed, %someLeft
  br i1 %interrupted, label %resume, label %slept
resume:
  ; A signal handler (a stop request) interrupted it: sleep what is left.
  ; Any other failure leaves nothing in %remaining and ends the step.
  call void @llvm.memmove.p0.p0.i64(ptr %ask, ptr %remaining, i64 16, i1 false)
  br label %again
slept:
  %rest = fsub double %left, %chunk
  br label %loop
done:
  ret void
}
)IR";
}

// Environment(name) and NameFromBytes(data, size). Windows reads the wide
// environment with _wgetenv, so names and values keep every character; Linux
// and wasm64 read getenv in UTF-8. A variable that is not set gives "".
// NameFromBytes checks the bytes as the program-argument decoder does
// (TextRuntime.cpp), so each malformed byte becomes U+FFFD: managed text must
// always be valid, because @duck.text.decode does not check it.
static std::string systemIR(const std::set<std::string> &nativeSymbols, Target target) {
  std::string ir = R"IR(
define internal ptr @duck.text.fromBytes(ptr %data, i64 %size) {
entry:
  %some = icmp sgt i64 %size, 0
  %n = select i1 %some, i64 %size, i64 0
  ; A terminated copy first: the checks below look one byte ahead, and the
  ; zero after the last byte is never a continuation byte.
  %raw = call ptr @duck.text.alloc(i64 %n, i64 1)
  %native = getelementptr i8, ptr %raw, i64 16
  call void @llvm.memcpy.p0.p0.i64(ptr %native, ptr %data, i64 %n, i1 false)
  ; A malformed byte becomes U+FFFD, three bytes, so 3n bytes suffice.
  %capacity = mul i64 %n, 3
  %out = call ptr @duck.text.alloc(i64 %capacity, i64 1)
  br label %loop
loop:
  %i = phi i64 [0, %entry], [%advance, %emit]
  %written = phi i64 [0, %entry], [%after, %emit]
  %more = icmp ult i64 %i, %n
  br i1 %more, label %lead, label %end
lead:
  %leadp = getelementptr i8, ptr %native, i64 %i
  %lead8 = load i8, ptr %leadp
  %first = zext i8 %lead8 to i32
  %ascii = icmp ult i32 %first, 128
  br i1 %ascii, label %plain, label %multi
plain:
  br label %emit
multi:
  %under = icmp ult i32 %first, 194
  %over = icmp ugt i32 %first, 244
  %badLead = or i1 %under, %over
  br i1 %badLead, label %invalid, label %start
start:
  %two = icmp ult i32 %first, 224
  %three = icmp ult i32 %first, 240
  %largeNeed = select i1 %three, i64 2, i64 3
  %need = select i1 %two, i64 1, i64 %largeNeed
  %largeMask = select i1 %three, i32 15, i32 7
  %mask = select i1 %two, i32 31, i32 %largeMask
  %largeLeast = select i1 %three, i32 2048, i32 65536
  %least = select i1 %two, i32 128, i32 %largeLeast
  %initial = and i32 %first, %mask
  br label %tail
tail:
  %k = phi i64 [1, %start], [%nextk, %accept]
  %cp = phi i32 [%initial, %start], [%combined, %accept]
  %complete = icmp ugt i64 %k, %need
  br i1 %complete, label %check, label %continuation
continuation:
  %offset = add i64 %i, %k
  %bytep = getelementptr i8, ptr %native, i64 %offset
  %byte8 = load i8, ptr %bytep
  %byte = zext i8 %byte8 to i32
  %tag = and i32 %byte, 192
  %follows = icmp eq i32 %tag, 128
  %inside = icmp ult i64 %offset, %n
  %usable = and i1 %follows, %inside
  br i1 %usable, label %accept, label %invalid
accept:
  %bits = and i32 %byte, 63
  %raised = shl i32 %cp, 6
  %combined = or i32 %raised, %bits
  %nextk = add i64 %k, 1
  br label %tail
check:
  %small = icmp ult i32 %cp, %least
  %large = icmp ugt i32 %cp, 1114111
  %range = and i32 %cp, -2048
  %surrogate = icmp eq i32 %range, 55296
  %wrong = or i1 %small, %large
  %rejected = or i1 %wrong, %surrogate
  br i1 %rejected, label %invalid, label %valid
valid:
  %width = add i64 %need, 1
  br label %emit
invalid:
  br label %emit
emit:
  %scalar = phi i32 [%first, %plain], [%cp, %valid], [65533, %invalid]
  %length = phi i64 [1, %plain], [%width, %valid], [1, %invalid]
  %after = call i64 @duck.text.encode(ptr %out, i64 %written, i32 %scalar, i64 1)
  %advance = add i64 %i, %length
  br label %loop
end:
  call void @duck.text.finish(ptr %out, i64 %written, i64 1)
  call void @duck.text.release(ptr %raw)
  ret ptr %out
}
)IR";

  if (target == Target::Windows) {
    if (!nativeSymbols.count("_wgetenv")) ir += "declare ptr @_wgetenv(ptr)\n";
    if (!nativeSymbols.count("wcslen")) ir += "declare i64 @wcslen(ptr)\n";

    return ir + R"IR(
define internal ptr @duck.env.get(ptr %name) {
entry:
  %units = getelementptr i8, ptr %name, i64 16
  %value = call ptr @_wgetenv(ptr %units)
  %set = icmp ne ptr %value, null
  br i1 %set, label %copy, label %empty
copy:
  %length = call i64 @wcslen(ptr %value)
  %text = call ptr @duck.text.alloc(i64 %length, i64 2)
  %to = getelementptr i8, ptr %text, i64 16
  %bytes = mul i64 %length, 2
  call void @llvm.memcpy.p0.p0.i64(ptr %to, ptr %value, i64 %bytes, i1 false)
  ret ptr %text
empty:
  %none = call ptr @duck.text.alloc(i64 0, i64 2)
  ret ptr %none
}
)IR";
  }

  if (!nativeSymbols.count("getenv")) ir += "declare ptr @getenv(ptr)\n";
  if (!nativeSymbols.count("strlen")) ir += "declare i64 @strlen(ptr)\n";

  return ir + R"IR(
define internal ptr @duck.env.get(ptr %name) {
entry:
  %utf8 = call ptr @duck.text.convert(ptr %name, i64 2, i64 1)
  %bytes = getelementptr i8, ptr %utf8, i64 16
  %value = call ptr @getenv(ptr %bytes)
  call void @duck.text.release(ptr %utf8)
  %set = icmp ne ptr %value, null
  br i1 %set, label %copy, label %empty
copy:
  %length = call i64 @strlen(ptr %value)
  %narrow = call ptr @duck.text.fromBytes(ptr %value, i64 %length)
  %wide = call ptr @duck.text.convert(ptr %narrow, i64 1, i64 2)
  call void @duck.text.release(ptr %narrow)
  ret ptr %wide
empty:
  %none = call ptr @duck.text.alloc(i64 0, i64 2)
  ret ptr %none
}
)IR";
}

std::string calendarRuntimeIR(const std::set<std::string> &nativeSymbols, Target target, bool withText) {
  return clockIR(nativeSymbols, target) + sleepIR(nativeSymbols, target) + (withText ? systemIR(nativeSymbols, target) : "") + R"IR(
@duck.calendar.dateFormat = private unnamed_addr constant [15 x i8] c"%04d-%02d-%02d\00"
@duck.calendar.separator = private unnamed_addr constant [2 x i8] c"T\00"
@duck.calendar.timeFormat = private unnamed_addr constant [15 x i8] c"%02d:%02d:%02d\00"
@duck.calendar.fractionFormat = private unnamed_addr constant [6 x i8] c".%09d\00"
@duck.calendar.newline = private unnamed_addr constant [2 x i8] c"\0A\00"

define internal void @duck.calendar.check(i1 %valid) {
entry:
  br i1 %valid, label %ok, label %fail
ok:
  ret void
fail:
  call void @llvm.trap()
  unreachable
}
define internal i32 @duck.char.make(i64 %v) {
entry:
  %range = icmp ule i64 %v, 1114111
  %low = icmp ult i64 %v, 55296
  %high = icmp ugt i64 %v, 57343
  %scalar = or i1 %low, %high
  %valid = and i1 %range, %scalar
  call void @duck.calendar.check(i1 %valid)
  %cp = trunc i64 %v to i32
  ret i32 %cp
}
define internal i64 @duck.date.monthDays(i64 %y, i64 %m) {
entry:
  %r4 = srem i64 %y, 4
  %r100 = srem i64 %y, 100
  %r400 = srem i64 %y, 400
  %by4 = icmp eq i64 %r4, 0
  %not100 = icmp ne i64 %r100, 0
  %by400 = icmp eq i64 %r400, 0
  %century = or i1 %not100, %by400
  %leap = and i1 %by4, %century
  %february = select i1 %leap, i64 29, i64 28
  %isFebruary = icmp eq i64 %m, 2
  %m4 = icmp eq i64 %m, 4
  %m6 = icmp eq i64 %m, 6
  %m9 = icmp eq i64 %m, 9
  %m11 = icmp eq i64 %m, 11
  %a = or i1 %m4, %m6
  %b = or i1 %m9, %m11
  %short = or i1 %a, %b
  %other = select i1 %short, i64 30, i64 31
  %days = select i1 %isFebruary, i64 %february, i64 %other
  ret i64 %days
}
; Howard Hinnant's days_from_civil, counted from 0001-01-01 instead of 1970.
define internal i32 @duck.date.make(i64 %y, i64 %m, i64 %d) {
entry:
  %y1 = icmp sge i64 %y, 1
  %y2 = icmp sle i64 %y, 9999
  %m1 = icmp sge i64 %m, 1
  %m2 = icmp sle i64 %m, 12
  %yearValid = and i1 %y1, %y2
  %monthValid = and i1 %m1, %m2
  %fieldsValid = and i1 %yearValid, %monthValid
  call void @duck.calendar.check(i1 %fieldsValid)
  %limit = call i64 @duck.date.monthDays(i64 %y, i64 %m)
  %d1 = icmp sge i64 %d, 1
  %d2 = icmp sle i64 %d, %limit
  %dayValid = and i1 %d1, %d2
  call void @duck.calendar.check(i1 %dayValid)
  %early = icmp sle i64 %m, 2
  %shift = zext i1 %early to i64
  %yy = sub i64 %y, %shift
  %era = sdiv i64 %yy, 400
  %eraYears = mul i64 %era, 400
  %yoe = sub i64 %yy, %eraYears
  %m9 = add i64 %m, 9
  %mp = srem i64 %m9, 12
  %t1 = mul i64 %mp, 153
  %t2 = add i64 %t1, 2
  %t3 = sdiv i64 %t2, 5
  %t4 = add i64 %t3, %d
  %doy = sub i64 %t4, 1
  %y365 = mul i64 %yoe, 365
  %y4 = sdiv i64 %yoe, 4
  %y100 = sdiv i64 %yoe, 100
  %u1 = add i64 %y365, %y4
  %u2 = sub i64 %u1, %y100
  %doe = add i64 %u2, %doy
  %eraDays = mul i64 %era, 146097
  %v1 = add i64 %eraDays, %doe
  %v2 = sub i64 %v1, 306
  %days = trunc i64 %v2 to i32
  ret i32 %days
}
; Inverse of make: {year, month, day}.
define internal {i32, i32, i32} @duck.date.civil(i32 %days) {
entry:
  %wide = sext i32 %days to i64
  %z = add i64 %wide, 306
  %era = sdiv i64 %z, 146097
  %eraDays = mul i64 %era, 146097
  %doe = sub i64 %z, %eraDays
  %a1 = sdiv i64 %doe, 1460
  %a2 = sdiv i64 %doe, 36524
  %a3 = sdiv i64 %doe, 146096
  %b1 = sub i64 %doe, %a1
  %b2 = add i64 %b1, %a2
  %b3 = sub i64 %b2, %a3
  %yoe = sdiv i64 %b3, 365
  %eraYears = mul i64 %era, 400
  %y0 = add i64 %yoe, %eraYears
  %c1 = mul i64 %yoe, 365
  %c2 = sdiv i64 %yoe, 4
  %c3 = sdiv i64 %yoe, 100
  %c4 = add i64 %c1, %c2
  %c5 = sub i64 %c4, %c3
  %doy = sub i64 %doe, %c5
  %p1 = mul i64 %doy, 5
  %p2 = add i64 %p1, 2
  %mp = sdiv i64 %p2, 153
  %q1 = mul i64 %mp, 153
  %q2 = add i64 %q1, 2
  %q3 = sdiv i64 %q2, 5
  %q4 = sub i64 %doy, %q3
  %d = add i64 %q4, 1
  %spring = icmp slt i64 %mp, 10
  %mA = add i64 %mp, 3
  %mB = sub i64 %mp, 9
  %m = select i1 %spring, i64 %mA, i64 %mB
  %january = icmp sle i64 %m, 2
  %bump = zext i1 %january to i64
  %y = add i64 %y0, %bump
  %y32 = trunc i64 %y to i32
  %m32 = trunc i64 %m to i32
  %d32 = trunc i64 %d to i32
  %r0 = insertvalue {i32, i32, i32} poison, i32 %y32, 0
  %r1 = insertvalue {i32, i32, i32} %r0, i32 %m32, 1
  %r2 = insertvalue {i32, i32, i32} %r1, i32 %d32, 2
  ret {i32, i32, i32} %r2
}
; ISO weekday: Monday = 1 ... Sunday = 7. 0001-01-01 is a Monday.
define internal i32 @duck.date.weekday(i32 %days) {
entry:
  %r = srem i32 %days, 7
  %w = add i32 %r, 1
  ret i32 %w
}
define internal i32 @duck.date.add(i32 %days, i64 %n) {
entry:
  %n1 = icmp sge i64 %n, -3652058
  %n2 = icmp sle i64 %n, 3652058
  %countValid = and i1 %n1, %n2
  call void @duck.calendar.check(i1 %countValid)
  %wide = sext i32 %days to i64
  %sum = add i64 %wide, %n
  %s1 = icmp sge i64 %sum, 0
  %s2 = icmp sle i64 %sum, 3652058
  %valid = and i1 %s1, %s2
  call void @duck.calendar.check(i1 %valid)
  %result = trunc i64 %sum to i32
  ret i32 %result
}
define internal i64 @duck.time.make(i64 %h, i64 %m, i64 %s, i64 %ns) {
entry:
  %hv = icmp ult i64 %h, 24
  %mv = icmp ult i64 %m, 60
  %sv = icmp ult i64 %s, 60
  %nv = icmp ult i64 %ns, 1000000000
  %a = and i1 %hv, %mv
  %b = and i1 %sv, %nv
  %valid = and i1 %a, %b
  call void @duck.calendar.check(i1 %valid)
  %hn = mul i64 %h, 3600000000000
  %mn = mul i64 %m, 60000000000
  %sn = mul i64 %s, 1000000000
  %t1 = add i64 %hn, %mn
  %t2 = add i64 %t1, %sn
  %t3 = add i64 %t2, %ns
  ret i64 %t3
}
; (nanos / divisor) % modulus, for hour, minute, second, and nanosecond parts.
define internal i32 @duck.time.part(i64 %nanos, i64 %divisor, i64 %modulus) {
entry:
  %q = sdiv i64 %nanos, %divisor
  %r = srem i64 %q, %modulus
  %part = trunc i64 %r to i32
  ret i32 %part
}
; mode: 1 = date, 2 = time, 3 = datetime. ISO 8601 extended format.
define internal void @duck.calendar.print(i32 %days, i64 %nanos, i32 %mode) {
entry:
  %dateBit = and i32 %mode, 1
  %hasDate = icmp ne i32 %dateBit, 0
  br i1 %hasDate, label %date, label %afterDate
date:
  %civil = call {i32, i32, i32} @duck.date.civil(i32 %days)
  %y = extractvalue {i32, i32, i32} %civil, 0
  %m = extractvalue {i32, i32, i32} %civil, 1
  %d = extractvalue {i32, i32, i32} %civil, 2
  call i32 (ptr, ...) @printf(ptr @duck.calendar.dateFormat, i32 %y, i32 %m, i32 %d)
  %both = icmp eq i32 %mode, 3
  br i1 %both, label %separator, label %afterDate
separator:
  call i32 (ptr, ...) @printf(ptr @duck.calendar.separator)
  br label %afterDate
afterDate:
  %timeBit = and i32 %mode, 2
  %hasTime = icmp ne i32 %timeBit, 0
  br i1 %hasTime, label %time, label %end
time:
  %h = call i32 @duck.time.part(i64 %nanos, i64 3600000000000, i64 24)
  %mi = call i32 @duck.time.part(i64 %nanos, i64 60000000000, i64 60)
  %s = call i32 @duck.time.part(i64 %nanos, i64 1000000000, i64 60)
  %f = call i32 @duck.time.part(i64 %nanos, i64 1, i64 1000000000)
  call i32 (ptr, ...) @printf(ptr @duck.calendar.timeFormat, i32 %h, i32 %mi, i32 %s)
  %fraction = icmp ne i32 %f, 0
  br i1 %fraction, label %digits, label %end
digits:
  call i32 (ptr, ...) @printf(ptr @duck.calendar.fractionFormat, i32 %f)
  br label %end
end:
  call i32 (ptr, ...) @printf(ptr @duck.calendar.newline)
  ret void
}
)IR";
}
} // namespace duck
