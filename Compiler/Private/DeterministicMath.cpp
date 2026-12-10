#include "DeterministicMath.h"

#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <map>
#include <stdexcept>
#include <vector>

// Every operation below must round exactly as IEEE 754 says, one at a time.
// Forbid contraction into fused multiply-add for the evaluating backend.
#if defined(_MSC_VER) && !defined(__clang__)
#pragma fp_contract(off)
#pragma float_control(precise, on)
#else
#pragma STDC FP_CONTRACT OFF
#endif

namespace duck {
namespace {
double fromBits(uint64_t bits) {
  double d;
  std::memcpy(&d, &bits, sizeof d);
  return d;
}

// Constants as exact bit patterns, computed once with rational arithmetic, so
// no host math library is involved in producing them.
const double Pi = fromBits(0x400921FB54442D18ull);
const double HalfPi = fromBits(0x3FF921FB54442D18ull);
const double QuarterPi = fromBits(0x3FE921FB54442D18ull);
const double ThreeQuarterPi = fromBits(0x4002D97C7F3321D2ull);
const double TwoOverPi = fromBits(0x3FE45F306DC9C883ull);
// pi/2 in two parts. The first has 33 significant bits, so n times it is
// exact for |n| < 2^20; the second is the rest of pi/2 rounded to double.
const double HalfPi1 = fromBits(0x3FF921FB54400000ull);
const double HalfPi2 = fromBits(0x3DD0B4611A626331ull);
// ln 2 in two parts (fdlibm). The first has 32 significant bits.
const double Ln2Hi = fromBits(0x3FE62E42FEE00000ull);
const double Ln2Lo = fromBits(0x3DEA39EF35793C76ull);
const double Ln2 = fromBits(0x3FE62E42FEFA39EFull);
const double InvLn2 = fromBits(0x3FF71547652B82FEull);
const double InvLn10 = fromBits(0x3FDBCB7B1526E50Eull);
const double Sqrt2 = fromBits(0x3FF6A09E667F3BCDull);
// atan(k / 8) for k = 0..8.
const double AtanEighths[9] = {
    0.0,
    fromBits(0x3FBFD5BA9AAC2F6Eull),
    fromBits(0x3FCF5B75F92C80DDull),
    fromBits(0x3FD6F61941E4DEF1ull),
    fromBits(0x3FDDAC670561BB4Full),
    fromBits(0x3FE1E00BABDEFEB4ull),
    fromBits(0x3FE4978FA3269EE1ull),
    fromBits(0x3FE700A7C5784634ull),
    fromBits(0x3FE921FB54442D18ull),
};
const double Infinity = fromBits(0x7FF0000000000000ull);
const double QuietNaN = fromBits(0x7FF8000000000000ull);
// Adding and subtracting 1.5 * 2^52 rounds to the nearest integer (ties to
// even) for |t| < 2^51, without a rounding instruction or library call.
const double RoundMagic = 6755399441055744.0;
const int64_t SignBit = INT64_MIN;
const int64_t MagnitudeBits = INT64_MAX;

// Polynomial coefficients, near-minimax (Chebyshev) fits made with mpmath at
// 50 digits and rounded to double. Each comment gives the fitted function and
// the worst error of the whole approximation, relative, after rounding.
std::vector<double> coefficients(std::initializer_list<uint64_t> bits) {
  std::vector<double> c;
  for (auto b : bits) c.push_back(fromBits(b));
  return c;
}
// sin r = r + r z P(z), z = r^2 <= (pi/4)^2. Error 2^-35.
const std::vector<double> SinePolynomial = coefficients(
    {0xBFC555555545E0ACull, 0x3F811110DEF2E1C9ull, 0xBF2A013A793B98CEull, 0x3EC6DBE0838A06E9ull});
// cos r = 1 + z P(z), z <= (pi/4)^2. Error 2^-31.8.
const std::vector<double> CosinePolynomial = coefficients(
    {0xBFDFFFFFFFAB1DA6ull, 0x3FA55554CBB440F1ull, 0xBF56C0E087F57EEBull, 0x3EF9A6F2BB019F50ull});
// e^r = 1 + r + r^2 P(r), |r| <= ln(2)/2. Error 2^-32.
const std::vector<double> ExpPolynomial =
    coefficients({0x3FE0000000B8F62Bull, 0x3FC5555555A78232ull, 0x3FA5554E9114ECF9ull, 0x3F81110E0F726534ull,
                  0x3F56D431504C53D3ull, 0x3F2A124E3F154D32ull});
// 2 atanh s = 2s + s z P(z), z = s^2 <= 0.0295. Error 2^-34.7; the precise
// one, 2^-42, is for Pow and Cbrt, which multiply the logarithm up.
const std::vector<double> LogPolynomial =
    coefficients({0x3FE5555554BB2B2Cull, 0x3FD9999EB5D84F14ull, 0x3FD245C438323E9Aull, 0x3FCDDCED7078DD3Aull});
const std::vector<double> PreciseLogPolynomial =
    coefficients({0x3FE5555555564E96ull, 0x3FD999998CAFBF2Aull, 0x3FD249323E4D7FC7ull, 0x3FCC67ADA017CF97ull,
                  0x3FC8C8C11E54D389ull});
// atan u = u + u z P(z), z = u^2 <= 1/256. Error 2^-40.
const std::vector<double> AtanPolynomial = coefficients({0xBFD55555551CB756ull, 0x3FC99991A3051C01ull, 0xBFC233E2CEFE7B72ull});

// ---------------------------------------------------------------------------
// Backend 1: evaluate in duckc.
struct Evaluate {
  using D = double;
  using I = int64_t;
  using B = bool;
  D c(double v) { return v; }
  I ci(int64_t v) { return v; }
  D add(D a, D b) { return a + b; }
  D sub(D a, D b) { return a - b; }
  D mul(D a, D b) { return a * b; }
  D div(D a, D b) { return a / b; }
  D neg(D a) { return -a; }
  D sqrt(D a) { return std::sqrt(a); } // correctly rounded under IEEE 754
  I bits(D a) {
    I r;
    std::memcpy(&r, &a, sizeof r);
    return r;
  }
  D real(I a) {
    D r;
    std::memcpy(&r, &a, sizeof r);
    return r;
  }
  I iadd(I a, I b) { return static_cast<I>(static_cast<uint64_t>(a) + static_cast<uint64_t>(b)); }
  I iand(I a, I b) { return a & b; }
  I ior(I a, I b) { return a | b; }
  I shl(I a, int s) { return static_cast<I>(static_cast<uint64_t>(a) << s); }
  I ashr(I a, int s) { return a < 0 ? ~(~a >> s) : a >> s; }
  I toInt(D a) { return static_cast<I>(a); } // only on integral values in range
  D toReal(I a) { return static_cast<D>(a); }
  B lt(D a, D b) { return a < b; }
  B le(D a, D b) { return a <= b; }
  B eq(D a, D b) { return a == b; }
  B isNaN(D a) { return a != a; }
  B ilt(I a, I b) { return a < b; }
  B ieq(I a, I b) { return a == b; }
  B both(B a, B b) { return a && b; }
  B either(B a, B b) { return a || b; }
  B no(B a) { return !a; }
  D pick(B c, D a, D b) { return c ? a : b; }
  I ipick(B c, I a, I b) { return c ? a : b; }
  D table(const double *values, int, I index) { return values[index]; } // index in range
};

// ---------------------------------------------------------------------------
// Backend 2: emit the same operations as LLVM IR, one instruction each.
struct Emit {
  struct D { std::string v; };
  struct I { std::string v; };
  struct B { std::string v; };
  std::string body;
  std::string globals; // constant tables the body loads from
  std::string prefix;  // the function's symbol, to name its tables
  int next = 0;
  int tables = 0;

  std::string fresh() { return "%t" + std::to_string(next++); }
  std::string line(const std::string &text) {
    auto id = fresh();
    body += "  " + id + " = " + text + "\n";
    return id;
  }
  static std::string hex(double v) {
    uint64_t b;
    std::memcpy(&b, &v, sizeof b);
    char text[32];
    std::snprintf(text, sizeof text, "0x%016llX", static_cast<unsigned long long>(b));
    return text;
  }
  D c(double v) { return {hex(v)}; }
  I ci(int64_t v) { return {std::to_string(v)}; }
  D op(const char *name, D a, D b) { return {line(std::string(name) + " double " + a.v + ", " + b.v)}; }
  D add(D a, D b) { return op("fadd", a, b); }
  D sub(D a, D b) { return op("fsub", a, b); }
  D mul(D a, D b) { return op("fmul", a, b); }
  D div(D a, D b) { return op("fdiv", a, b); }
  D neg(D a) { return {line("fneg double " + a.v)}; }
  D sqrt(D a) { return {line("call double @llvm.sqrt.f64(double " + a.v + ")")}; }
  I bits(D a) { return {line("bitcast double " + a.v + " to i64")}; }
  D real(I a) { return {line("bitcast i64 " + a.v + " to double")}; }
  I iop(const char *name, I a, I b) { return {line(std::string(name) + " i64 " + a.v + ", " + b.v)}; }
  I iadd(I a, I b) { return iop("add", a, b); }
  I iand(I a, I b) { return iop("and", a, b); }
  I ior(I a, I b) { return iop("or", a, b); }
  I shl(I a, int s) { return iop("shl", a, ci(s)); }
  I ashr(I a, int s) { return iop("ashr", a, ci(s)); }
  I toInt(D a) { return {line("fptosi double " + a.v + " to i64")}; }
  D toReal(I a) { return {line("sitofp i64 " + a.v + " to double")}; }
  B cmp(const char *pred, D a, D b) { return {line(std::string("fcmp ") + pred + " double " + a.v + ", " + b.v)}; }
  B lt(D a, D b) { return cmp("olt", a, b); }
  B le(D a, D b) { return cmp("ole", a, b); }
  B eq(D a, D b) { return cmp("oeq", a, b); }
  B isNaN(D a) { return cmp("uno", a, a); }
  B ilt(I a, I b) { return {line("icmp slt i64 " + a.v + ", " + b.v)}; }
  B ieq(I a, I b) { return {line("icmp eq i64 " + a.v + ", " + b.v)}; }
  B both(B a, B b) { return {line("and i1 " + a.v + ", " + b.v)}; }
  B either(B a, B b) { return {line("or i1 " + a.v + ", " + b.v)}; }
  B no(B a) { return {line("xor i1 " + a.v + ", true")}; }
  D pick(B c, D a, D b) { return {line("select i1 " + c.v + ", double " + a.v + ", double " + b.v)}; }
  I ipick(B c, I a, I b) { return {line("select i1 " + c.v + ", i64 " + a.v + ", i64 " + b.v)}; }
  D table(const double *values, int count, I index) {
    const std::string name = "@\"" + prefix + ".table" + std::to_string(tables++) + "\"";
    const std::string type = "[" + std::to_string(count) + " x double]";
    globals += name + " = internal unnamed_addr constant " + type + " [";
    for (int i = 0; i < count; ++i) globals += std::string(i ? ", " : "") + "double " + hex(values[i]);
    globals += "]\n";
    auto slot = line("getelementptr inbounds " + type + ", ptr " + name + ", i64 0, i64 " + index.v);
    return {line("load double, ptr " + slot)};
  }
};

// ---------------------------------------------------------------------------
// The functions, written once for both backends. All values are doubles; the
// float argument is widened exactly and the result rounded to float once.
// Branches are selects, so both sides are computed and the code is straight.
template <class K> using D = typename K::D;
template <class K> using I = typename K::I;
template <class K> using B = typename K::B;

// c[0] + c[1] x + ... + c[n] x^n by Estrin's scheme: pairs a + b x, then
// pairs of those in x^2, and so on, so the steps can run side by side.
template <class K> D<K> polynomial(K &k, D<K> x, const std::vector<double> &c) {
  std::vector<D<K>> terms;
  for (double v : c) terms.push_back(k.c(v));
  while (terms.size() > 1) {
    std::vector<D<K>> pairs;
    for (size_t i = 0; i + 1 < terms.size(); i += 2) pairs.push_back(k.add(terms[i], k.mul(terms[i + 1], x)));
    if (terms.size() % 2) pairs.push_back(terms.back());
    terms = pairs;
    if (terms.size() > 1) x = k.mul(x, x);
  }
  return terms[0];
}
template <class K> D<K> roundToInteger(K &k, D<K> t) {
  return k.sub(k.add(t, k.c(RoundMagic)), k.c(RoundMagic));
}
template <class K> D<K> magnitude(K &k, D<K> x) { return k.real(k.iand(k.bits(x), k.ci(MagnitudeBits))); }
// |m| with the sign of s.
template <class K> D<K> withSignOf(K &k, D<K> m, D<K> s) {
  return k.real(k.ior(k.iand(k.bits(m), k.ci(MagnitudeBits)), k.iand(k.bits(s), k.ci(SignBit))));
}
template <class K> B<K> signBit(K &k, D<K> x) { return k.ilt(k.bits(x), k.ci(0)); }
template <class K> D<K> clamp(K &k, D<K> x, double low, double high) {
  return k.pick(k.lt(x, k.c(low)), k.c(low), k.pick(k.lt(k.c(high), x), k.c(high), x));
}

// e^x for any x that is not NaN. Infinities and large values saturate at
// e^±700, which is far outside float range.
template <class K> D<K> expCore(K &k, D<K> x) {
  x = clamp(k, x, -700.0, 700.0);
  auto n = roundToInteger(k, k.mul(x, k.c(InvLn2)));
  auto r = k.sub(k.sub(x, k.mul(n, k.c(Ln2Hi))), k.mul(n, k.c(Ln2Lo))); // |r| <= 0.35
  auto p = k.add(k.add(k.c(1.0), r), k.mul(k.mul(r, r), polynomial(k, r, ExpPolynomial)));
  auto scale = k.real(k.shl(k.iadd(k.toInt(n), k.ci(1023)), 52)); // 2^n, |n| <= 1010
  return k.mul(p, scale);
}

// ln x for finite x > 0.
template <class K> D<K> logCore(K &k, D<K> x, bool precise = false) {
  auto bits = k.bits(x);
  auto exponent = k.iadd(k.ashr(bits, 52), k.ci(-1023));
  auto m = k.real(k.ior(k.iand(bits, k.ci(0x000FFFFFFFFFFFFFll)), k.ci(0x3FF0000000000000ll))); // [1, 2)
  auto high = k.lt(k.c(Sqrt2), m);
  m = k.pick(high, k.mul(m, k.c(0.5)), m); // [sqrt(1/2), sqrt(2)]
  exponent = k.ipick(high, k.iadd(exponent, k.ci(1)), exponent);
  // ln m = 2 atanh(s), s = (m - 1) / (m + 1), |s| <= 0.172
  auto s = k.div(k.sub(m, k.c(1.0)), k.add(m, k.c(1.0)));
  auto z = k.mul(s, s);
  auto series = k.add(k.add(s, s), k.mul(k.mul(s, z), polynomial(k, z, precise ? PreciseLogPolynomial : LogPolynomial)));
  auto e = k.toReal(exponent);
  return k.add(k.mul(e, k.c(Ln2Hi)), k.add(k.mul(e, k.c(Ln2Lo)), series));
}

// atan a for a >= 0, including +infinity. Not NaN.
template <class K> D<K> atanCore(K &k, D<K> a) {
  auto inverted = k.lt(k.c(1.0), a);
  auto t = k.pick(inverted, k.div(k.c(1.0), a), a); // [0, 1]
  // atan t = atan c + atan((t - c) / (1 + t c)), c the nearest multiple of 1/8
  auto eighths = roundToInteger(k, k.mul(t, k.c(8.0)));
  auto c = k.mul(eighths, k.c(0.125));
  auto u = k.div(k.sub(t, c), k.add(k.c(1.0), k.mul(t, c))); // |u| <= 1/16
  auto z = k.mul(u, u);
  auto small = k.add(u, k.mul(k.mul(u, z), polynomial(k, z, AtanPolynomial)));
  auto r = k.add(k.table(AtanEighths, 9, k.toInt(eighths)), small);
  return k.pick(inverted, k.sub(k.c(HalfPi), r), r);
}

// sin and cos of x reduced by multiples of pi/2. Accurate for |x| < 2^20,
// still bounded and deterministic up to 2^30.
template <class K> void sinCosCore(K &k, D<K> x, D<K> &sine, D<K> &cosine, I<K> &quadrant) {
  auto n = roundToInteger(k, k.mul(x, k.c(TwoOverPi)));
  auto r = k.sub(k.sub(x, k.mul(n, k.c(HalfPi1))), k.mul(n, k.c(HalfPi2))); // |r| <= pi/4
  quadrant = k.iand(k.toInt(n), k.ci(3));
  auto z = k.mul(r, r);
  sine = k.add(r, k.mul(k.mul(r, z), polynomial(k, z, SinePolynomial)));
  cosine = k.add(k.c(1.0), k.mul(z, polynomial(k, z, CosinePolynomial)));
}

template <class K> D<K> trig(K &k, D<K> x, int which) { // 0 sin, 1 cos, 2 tan
  auto bad = k.no(k.lt(magnitude(k, x), k.c(1073741824.0))); // NaN, infinity, |x| >= 2^30
  auto safe = k.pick(bad, k.c(0.0), x);
  D<K> s, c;
  I<K> q;
  sinCosCore(k, safe, s, c, q);
  // Quadrant q: sin x is s, c, -s, -c and cos x is c, -s, -c, s. One select
  // picks the polynomial and one the sign; this measured faster than a chain
  // of four and than flipping the sign bit as an integer.
  auto odd = k.ieq(k.iand(q, k.ci(1)), k.ci(1));
  D<K> r;
  if (which == 2) r = k.pick(odd, k.neg(k.div(c, s)), k.div(s, c));
  else {
    auto v = which == 0 ? k.pick(odd, c, s) : k.pick(odd, s, c);
    auto negative = k.ieq(k.iand(which == 0 ? q : k.iadd(q, k.ci(1)), k.ci(2)), k.ci(2));
    r = k.pick(negative, k.neg(v), v);
  }
  return k.pick(bad, k.c(QuietNaN), r);
}

template <class K> D<K> asinF(K &k, D<K> x) {
  auto a = magnitude(k, x);
  auto v = k.div(a, k.sqrt(k.mul(k.sub(k.c(1.0), a), k.add(k.c(1.0), a)))); // NaN for |x| > 1
  auto nan = k.isNaN(v);
  auto r = withSignOf(k, atanCore(k, k.pick(nan, k.c(0.0), v)), x);
  return k.pick(nan, k.c(QuietNaN), r);
}
template <class K> D<K> acosF(K &k, D<K> x) {
  auto v = k.sqrt(k.div(k.sub(k.c(1.0), x), k.add(k.c(1.0), x))); // acos x = 2 atan sqrt((1-x)/(1+x))
  auto nan = k.isNaN(v);
  auto r = k.mul(k.c(2.0), atanCore(k, k.pick(nan, k.c(0.0), v)));
  return k.pick(nan, k.c(QuietNaN), r);
}
template <class K> D<K> atanF(K &k, D<K> x) {
  auto nan = k.isNaN(x);
  auto a = magnitude(k, x);
  auto r = withSignOf(k, atanCore(k, k.pick(nan, k.c(0.0), a)), x);
  return k.pick(nan, x, r);
}
template <class K> D<K> atan2F(K &k, D<K> y, D<K> x) {
  auto nan = k.either(k.isNaN(x), k.isNaN(y));
  auto ax = magnitude(k, x), ay = magnitude(k, y);
  auto bothZero = k.both(k.eq(ax, k.c(0.0)), k.eq(ay, k.c(0.0)));
  auto bothInfinite = k.both(k.eq(ax, k.c(Infinity)), k.eq(ay, k.c(Infinity)));
  auto undefined = k.either(nan, k.either(bothZero, bothInfinite));
  auto ratio = k.pick(undefined, k.c(0.0), k.div(ay, ax)); // +infinity when x is zero
  auto angle = atanCore(k, ratio);
  auto behind = signBit(k, x); // x < 0 or x = -0
  auto base = k.pick(behind, k.sub(k.c(Pi), angle), angle);
  base = k.pick(bothInfinite, k.pick(behind, k.c(ThreeQuarterPi), k.c(QuarterPi)), base);
  return k.pick(nan, k.c(QuietNaN), withSignOf(k, base, y));
}

template <class K> D<K> hyperbolic(K &k, D<K> x, int which) { // 0 sinh, 1 cosh, 2 tanh
  auto nan = k.isNaN(x);
  auto a = k.pick(nan, k.c(0.0), magnitude(k, x));
  auto z = k.mul(a, a);
  // Taylor terms to a^9 and a^8: for a < 0.25 the rest is below 2^-36.
  const std::vector<double> sc{1.0 / 6.0, 1.0 / 120.0, 1.0 / 5040.0, 1.0 / 362880.0};
  const std::vector<double> cc{1.0 / 2.0, 1.0 / 24.0, 1.0 / 720.0, 1.0 / 40320.0};
  auto small = k.lt(a, k.c(0.25));
  auto smallSinh = k.add(a, k.mul(k.mul(a, z), polynomial(k, z, sc)));
  auto smallCosh = k.add(k.c(1.0), k.mul(z, polynomial(k, z, cc)));
  D<K> r;
  if (which == 2) {
    auto capped = k.pick(k.lt(k.c(20.0), a), k.c(20.0), a); // tanh 20 rounds to 1
    auto e2 = expCore(k, k.add(capped, capped));
    auto large = k.div(k.sub(e2, k.c(1.0)), k.add(e2, k.c(1.0)));
    r = k.pick(small, k.div(smallSinh, smallCosh), large);
  } else {
    auto e = expCore(k, a);
    auto inverse = k.div(k.c(1.0), e);
    if (which == 0) r = k.pick(small, smallSinh, k.mul(k.sub(e, inverse), k.c(0.5)));
    else r = k.mul(k.add(e, inverse), k.c(0.5));
  }
  if (which != 1) r = withSignOf(k, r, x);
  return k.pick(nan, x, r);
}

template <class K> D<K> expF(K &k, D<K> x, double scale) { // e^(scale x)
  auto nan = k.isNaN(x);
  auto safe = k.pick(nan, k.c(0.0), x);
  if (scale != 1.0) safe = k.mul(safe, k.c(scale));
  return k.pick(nan, x, expCore(k, safe));
}

template <class K> D<K> logF(K &k, D<K> x, double scale) { // ln x * scale
  auto valid = k.both(k.lt(k.c(0.0), x), k.lt(x, k.c(Infinity)));
  auto r = logCore(k, k.pick(valid, x, k.c(1.0)));
  if (scale != 1.0) r = k.mul(r, k.c(scale));
  auto special = k.pick(k.eq(x, k.c(0.0)), k.c(-Infinity), k.pick(k.eq(x, k.c(Infinity)), k.c(Infinity), k.c(QuietNaN)));
  return k.pick(valid, r, special);
}

template <class K> D<K> powF(K &k, D<K> x, D<K> y) {
  auto ax = magnitude(k, x), ay = magnitude(k, y);
  auto anyNaN = k.either(k.isNaN(x), k.isNaN(y));
  // A float of magnitude 2^24 or more is an even integer.
  auto huge = k.le(k.c(16777216.0), ay);
  auto rounded = roundToInteger(k, k.pick(k.lt(ay, k.c(16777216.0)), y, k.c(0.0)));
  auto integral = k.either(huge, k.eq(rounded, y));
  auto odd = k.both(k.no(huge), k.both(k.eq(rounded, y), k.ieq(k.iand(k.toInt(rounded), k.ci(1)), k.ci(1))));
  auto finitePositive = k.both(k.lt(k.c(0.0), ax), k.lt(ax, k.c(Infinity)));
  auto power = k.mul(y, logCore(k, k.pick(finitePositive, ax, k.c(1.0)), true));
  auto result = expCore(k, k.pick(k.isNaN(power), k.c(0.0), power));
  auto positiveY = k.lt(k.c(0.0), y);
  result = k.pick(k.eq(ax, k.c(0.0)), k.pick(positiveY, k.c(0.0), k.c(Infinity)), result);
  result = k.pick(k.eq(ax, k.c(Infinity)), k.pick(positiveY, k.c(Infinity), k.c(0.0)), result);
  result = k.pick(k.eq(ax, k.c(1.0)), k.c(1.0), result); // includes (-1)^±infinity
  result = k.pick(k.both(signBit(k, x), odd), k.neg(result), result);
  // A finite negative base has no real non-integer power; (-infinity)^y does.
  auto finiteNegative = k.both(k.lt(x, k.c(0.0)), k.lt(k.c(-Infinity), x));
  result = k.pick(k.both(finiteNegative, k.no(integral)), k.c(QuietNaN), result);
  result = k.pick(anyNaN, k.c(QuietNaN), result);
  result = k.pick(k.eq(x, k.c(1.0)), k.c(1.0), result); // 1^y = 1, even for NaN y
  return k.pick(k.eq(y, k.c(0.0)), k.c(1.0), result);   // x^0 = 1, even for NaN x
}

template <class K> D<K> cbrtF(K &k, D<K> x) {
  auto a = magnitude(k, x);
  auto valid = k.both(k.lt(k.c(0.0), a), k.lt(a, k.c(Infinity)));
  auto third = k.mul(logCore(k, k.pick(valid, a, k.c(1.0)), true), k.c(1.0 / 3.0));
  return k.pick(valid, withSignOf(k, expCore(k, third), x), x); // ±0, ±infinity, NaN unchanged
}

template <class K> D<K> hypotF(K &k, D<K> x, D<K> y) {
  // The squares of floats are exact in double and cannot overflow it.
  auto infinite = k.either(k.eq(magnitude(k, x), k.c(Infinity)), k.eq(magnitude(k, y), k.c(Infinity)));
  auto r = k.sqrt(k.add(k.mul(x, x), k.mul(y, y)));
  return k.pick(infinite, k.c(Infinity), r);
}

template <class K> D<K> dispatch(K &k, const std::string &name, D<K> a, D<K> b) {
  if (name == "Sin") return trig(k, a, 0);
  if (name == "Cos") return trig(k, a, 1);
  if (name == "Tan") return trig(k, a, 2);
  if (name == "Asin") return asinF(k, a);
  if (name == "Acos") return acosF(k, a);
  if (name == "Atan") return atanF(k, a);
  if (name == "Atan2") return atan2F(k, a, b);
  if (name == "Sinh") return hyperbolic(k, a, 0);
  if (name == "Cosh") return hyperbolic(k, a, 1);
  if (name == "Tanh") return hyperbolic(k, a, 2);
  if (name == "Exp") return expF(k, a, 1.0);
  if (name == "Exp2") return expF(k, a, Ln2);
  if (name == "Log") return logF(k, a, 1.0);
  if (name == "Log2") return logF(k, a, InvLn2);
  if (name == "Log10") return logF(k, a, InvLn10);
  if (name == "Pow") return powF(k, a, b);
  if (name == "Cbrt") return cbrtF(k, a);
  if (name == "Hypot") return hypotF(k, a, b);
  throw std::logic_error("no deterministic Math." + name);
}

const std::map<std::string, int> &functions() {
  static const std::map<std::string, int> arity{
      {"Sin", 1},  {"Cos", 1},   {"Tan", 1},   {"Asin", 1}, {"Acos", 1}, {"Atan", 1},
      {"Atan2", 2}, {"Sinh", 1}, {"Cosh", 1},  {"Tanh", 1}, {"Exp", 1},  {"Exp2", 1},
      {"Log", 1},  {"Log2", 1},  {"Log10", 1}, {"Pow", 2},  {"Cbrt", 1}, {"Hypot", 2}};
  return arity;
}
} // namespace

bool deterministicMathName(const std::string &name) { return functions().count(name) != 0; }

int deterministicMathArity(const std::string &name) { return functions().at(name); }

std::string deterministicMathSymbol(const std::string &name) {
  std::string lower = name;
  for (auto &ch : lower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  return "duck.math." + lower;
}

bool deterministicMathNeedsSqrt(const std::string &name) {
  return name == "Asin" || name == "Acos" || name == "Hypot";
}

std::string deterministicMathIR(const std::string &name) {
  const int arity = deterministicMathArity(name);
  Emit k;
  k.prefix = deterministicMathSymbol(name);
  auto a = Emit::D{k.line("fpext float %a to double")};
  auto b = arity == 2 ? Emit::D{k.line("fpext float %b to double")} : a;
  auto result = dispatch(k, name, a, b);
  auto narrowed = k.line("fptrunc double " + result.v + " to float");
  std::string text = "\n" + k.globals + "define internal float @" + deterministicMathSymbol(name) + "(float %a" +
                     (arity == 2 ? ", float %b" : "") + ") {\nentry:\n" + k.body + "  ret float " + narrowed + "\n}\n";
  return text;
}

float deterministicMath(const std::string &name, float a, float b) {
  Evaluate k;
  double r = dispatch(k, name, static_cast<double>(a), static_cast<double>(b));
  return static_cast<float>(r);
}
} // namespace duck
