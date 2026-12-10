#include "Pipeline.h"
namespace duck {
// (string)n and (name)n for fixed-width integers and floats.
//
// Integers print in decimal. A float or double prints the fewest significant
// digits that read back as exactly the same value, laid out the way
// JavaScript's Number.prototype.toString does: plain notation for decimal
// exponents -7 < E < 21 (0.1, 100, 0.000001), and d.ddde+XX outside it
// (1e+21, 1.5e-7). Negative zero keeps its sign ("-0"); NaN and infinities
// are "nan", "inf" and "-inf", as Print writes them.
//
// The digits come from the C library: snprintf "%.*e" with 1, 2, ... digits
// until strtod (strtof for a float) gives the value back. The UCRT, glibc and
// musl (emscripten) all format and parse exactly, so the text is the same on
// every platform.
std::string numberTextRuntimeIR() {
  return R"IR(
@duck.number.eFormat = private unnamed_addr constant [5 x i8] c"%.*e\00"
@duck.number.signed = private unnamed_addr constant [5 x i8] c"%lld\00"
@duck.number.unsigned = private unnamed_addr constant [5 x i8] c"%llu\00"

; ASCII bytes to new text of the given width (1 name, 2 string).
define internal ptr @duck.number.bytes(ptr %bytes, i64 %length, i64 %width) {
entry:
  %p = call ptr @duck.text.alloc(i64 %length, i64 %width)
  %data = getelementptr i8, ptr %p, i64 16
  %wide = icmp eq i64 %width, 2
  br label %loop
loop:
  %i = phi i64 [0, %entry], [%next, %step]
  %more = icmp ult i64 %i, %length
  br i1 %more, label %body, label %done
body:
  %source = getelementptr i8, ptr %bytes, i64 %i
  %c = load i8, ptr %source
  br i1 %wide, label %unit16, label %unit8
unit16:
  %u = zext i8 %c to i16
  %target16 = getelementptr i16, ptr %data, i64 %i
  store i16 %u, ptr %target16
  br label %step
unit8:
  %target8 = getelementptr i8, ptr %data, i64 %i
  store i8 %c, ptr %target8
  br label %step
step:
  %next = add i64 %i, 1
  br label %loop
done:
  ret ptr %p
}

define internal ptr @duck.integer.text(i64 %v, i1 %unsigned, i64 %width) {
entry:
  %buffer = alloca [32 x i8]
  %format = select i1 %unsigned, ptr @duck.number.unsigned, ptr @duck.number.signed
  %n = call i32 (ptr, i64, ptr, ...) @snprintf(ptr %buffer, i64 32, ptr %format, i64 %v)
  %length = sext i32 %n to i64
  %text = call ptr @duck.number.bytes(ptr %buffer, i64 %length, i64 %width)
  ret ptr %text
}

define internal void @duck.number.put(ptr %out, ptr %k, i8 %c) {
entry:
  %i = load i64, ptr %k
  %at = getelementptr i8, ptr %out, i64 %i
  store i8 %c, ptr %at
  %next = add i64 %i, 1
  store i64 %next, ptr %k
  ret void
}

; digits[from, to)
define internal void @duck.number.putDigits(ptr %out, ptr %k, ptr %digits, i64 %from, i64 %to) {
entry:
  br label %loop
loop:
  %i = phi i64 [%from, %entry], [%next, %body]
  %more = icmp slt i64 %i, %to
  br i1 %more, label %body, label %done
body:
  %at = getelementptr i8, ptr %digits, i64 %i
  %c = load i8, ptr %at
  call void @duck.number.put(ptr %out, ptr %k, i8 %c)
  %next = add i64 %i, 1
  br label %loop
done:
  ret void
}

define internal void @duck.number.putZeros(ptr %out, ptr %k, i64 %count) {
entry:
  br label %loop
loop:
  %i = phi i64 [0, %entry], [%next, %body]
  %more = icmp slt i64 %i, %count
  br i1 %more, label %body, label %done
body:
  call void @duck.number.put(ptr %out, ptr %k, i8 48)
  %next = add i64 %i, 1
  br label %loop
done:
  ret void
}

; A decimal exponent magnitude below 1000, without leading zeros.
define internal void @duck.number.putExponent(ptr %out, ptr %k, i64 %e) {
entry:
  %h = udiv i64 %e, 100
  %rest = urem i64 %e, 100
  %t = udiv i64 %rest, 10
  %o = urem i64 %e, 10
  %hasHundreds = icmp uge i64 %e, 100
  %hasTens = icmp uge i64 %e, 10
  br i1 %hasHundreds, label %hundreds, label %tensCheck
hundreds:
  %hc64 = add i64 %h, 48
  %hc = trunc i64 %hc64 to i8
  call void @duck.number.put(ptr %out, ptr %k, i8 %hc)
  br label %tensCheck
tensCheck:
  br i1 %hasTens, label %tens, label %ones
tens:
  %tc64 = add i64 %t, 48
  %tc = trunc i64 %tc64 to i8
  call void @duck.number.put(ptr %out, ptr %k, i8 %tc)
  br label %ones
ones:
  %oc64 = add i64 %o, 48
  %oc = trunc i64 %oc64 to i8
  call void @duck.number.put(ptr %out, ptr %k, i8 %oc)
  ret void
}

; %single: x holds a float value, which must read back with strtof.
define internal ptr @duck.real.text(double %x, i1 %single, i64 %width) {
entry:
  %buffer = alloca [48 x i8]
  %digits = alloca [24 x i8]
  %out = alloca [48 x i8]
  %k = alloca i64
  store i64 0, ptr %k
  %bits = bitcast double %x to i64
  %negative = icmp slt i64 %bits, 0
  %abs = call double @llvm.fabs.f64(double %x)
  %nan = fcmp uno double %x, %x
  br i1 %nan, label %nanText, label %sign
nanText:
  call void @duck.number.put(ptr %out, ptr %k, i8 110)
  call void @duck.number.put(ptr %out, ptr %k, i8 97)
  call void @duck.number.put(ptr %out, ptr %k, i8 110)
  br label %finish
sign:
  br i1 %negative, label %minus, label %signed
minus:
  call void @duck.number.put(ptr %out, ptr %k, i8 45)
  br label %signed
signed:
  %infinite = fcmp oeq double %abs, 0x7FF0000000000000
  br i1 %infinite, label %infText, label %search
infText:
  call void @duck.number.put(ptr %out, ptr %k, i8 105)
  call void @duck.number.put(ptr %out, ptr %k, i8 110)
  call void @duck.number.put(ptr %out, ptr %k, i8 102)
  br label %finish
search:
  %p = phi i32 [1, %signed], [%nextP, %retry]
  %decimals = sub i32 %p, 1
  %ignored = call i32 (ptr, i64, ptr, ...) @snprintf(ptr %buffer, i64 48, ptr @duck.number.eFormat, i32 %decimals, double %abs)
  br i1 %single, label %backSingle, label %backDouble
backSingle:
  %f = call float @strtof(ptr %buffer, ptr null)
  %absF = fptrunc double %abs to float
  %sameF = fcmp oeq float %f, %absF
  br label %compare
backDouble:
  %d = call double @strtod(ptr %buffer, ptr null)
  %sameD = fcmp oeq double %d, %abs
  br label %compare
compare:
  %same = phi i1 [%sameF, %backSingle], [%sameD, %backDouble]
  %last = icmp uge i32 %p, 17
  %stop = or i1 %same, %last
  br i1 %stop, label %scan, label %retry
retry:
  %nextP = add i32 %p, 1
  br label %search
scan:
  ; "d.ddde+XX": keep the digits, skip the point, stop at 'e'.
  %j = phi i64 [0, %compare], [%nextJ, %digit]
  %n = phi i64 [0, %compare], [%nextN, %digit]
  %cAt = getelementptr i8, ptr %buffer, i64 %j
  %c = load i8, ptr %cAt
  %isE = icmp eq i8 %c, 101
  br i1 %isE, label %exponent, label %digit
digit:
  %isPoint = icmp eq i8 %c, 46
  %dAt = getelementptr i8, ptr %digits, i64 %n
  store i8 %c, ptr %dAt
  %advance = select i1 %isPoint, i64 0, i64 1
  %nextN = add i64 %n, %advance
  %nextJ = add i64 %j, 1
  br label %scan
exponent:
  %signAt = add i64 %j, 1
  %signP = getelementptr i8, ptr %buffer, i64 %signAt
  %signC = load i8, ptr %signP
  %exponentNegative = icmp eq i8 %signC, 45
  %firstE = add i64 %j, 2
  br label %expLoop
expLoop:
  %q = phi i64 [%firstE, %exponent], [%nextQ, %expDigit]
  %acc = phi i64 [0, %exponent], [%nextAcc, %expDigit]
  %ecAt = getelementptr i8, ptr %buffer, i64 %q
  %ec = load i8, ptr %ecAt
  %ended = icmp eq i8 %ec, 0
  br i1 %ended, label %layout, label %expDigit
expDigit:
  %ev = zext i8 %ec to i64
  %value = sub i64 %ev, 48
  %scaled = mul i64 %acc, 10
  %nextAcc = add i64 %scaled, %value
  %nextQ = add i64 %q, 1
  br label %expLoop
layout:
  %negatedE = sub i64 0, %acc
  %e = select i1 %exponentNegative, i64 %negatedE, i64 %acc
  %large = icmp sge i64 %e, 21
  %tiny = icmp sle i64 %e, -7
  %scientific = or i1 %large, %tiny
  br i1 %scientific, label %sci, label %plain
sci:
  call void @duck.number.putDigits(ptr %out, ptr %k, ptr %digits, i64 0, i64 1)
  %several = icmp ugt i64 %n, 1
  br i1 %several, label %sciFraction, label %sciExponent
sciFraction:
  call void @duck.number.put(ptr %out, ptr %k, i8 46)
  call void @duck.number.putDigits(ptr %out, ptr %k, ptr %digits, i64 1, i64 %n)
  br label %sciExponent
sciExponent:
  call void @duck.number.put(ptr %out, ptr %k, i8 101)
  %eSign = select i1 %exponentNegative, i8 45, i8 43
  call void @duck.number.put(ptr %out, ptr %k, i8 %eSign)
  call void @duck.number.putExponent(ptr %out, ptr %k, i64 %acc)
  br label %finish
plain:
  %lastDigit = sub i64 %n, 1
  %whole = icmp sge i64 %e, %lastDigit
  br i1 %whole, label %integer, label %fractionCheck
integer:
  call void @duck.number.putDigits(ptr %out, ptr %k, ptr %digits, i64 0, i64 %n)
  %zeros = sub i64 %e, %lastDigit
  call void @duck.number.putZeros(ptr %out, ptr %k, i64 %zeros)
  br label %finish
fractionCheck:
  %atLeastOne = icmp sge i64 %e, 0
  br i1 %atLeastOne, label %middle, label %small
middle:
  %point = add i64 %e, 1
  call void @duck.number.putDigits(ptr %out, ptr %k, ptr %digits, i64 0, i64 %point)
  call void @duck.number.put(ptr %out, ptr %k, i8 46)
  call void @duck.number.putDigits(ptr %out, ptr %k, ptr %digits, i64 %point, i64 %n)
  br label %finish
small:
  call void @duck.number.put(ptr %out, ptr %k, i8 48)
  call void @duck.number.put(ptr %out, ptr %k, i8 46)
  %leading = sub i64 %acc, 1
  call void @duck.number.putZeros(ptr %out, ptr %k, i64 %leading)
  call void @duck.number.putDigits(ptr %out, ptr %k, ptr %digits, i64 0, i64 %n)
  br label %finish
finish:
  %length = load i64, ptr %k
  %text = call ptr @duck.number.bytes(ptr %out, i64 %length, i64 %width)
  ret ptr %text
}
)IR";
}
} // namespace duck
