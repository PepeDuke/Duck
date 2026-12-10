#pragma once
#include <string>

namespace duck {
// Deterministic float math: Math.Sin and the other transcendental functions
// on float, computed with plain IEEE double operations (+ - * / sqrt,
// comparisons, bit moves) in a fixed order. No C library call, no fused
// multiply-add, no reassociation, so every target and every host gives the
// same bits. Accuracy is about one unit in the last place of the float
// result, not correctly rounded.
//
// Each function is written once (DeterministicMath.cpp) and run by two
// backends: one evaluates it in duckc for compile-time calls, the other
// emits the identical operations as LLVM IR for the program.

// True for the Math functions that have a deterministic float version.
bool deterministicMathName(const std::string &name);
// The module-local IR symbol, without '@', e.g. "duck.math.sin".
std::string deterministicMathSymbol(const std::string &name);
// The complete internal definition of that symbol. It calls only
// llvm.sqrt.f64, which the caller must declare (see deterministicMathNeedsSqrt).
std::string deterministicMathIR(const std::string &name);
bool deterministicMathNeedsSqrt(const std::string &name);
// Number of float arguments: 1, or 2 for Atan2, Pow and Hypot.
int deterministicMathArity(const std::string &name);
// The same function evaluated in duckc. b is ignored by one-argument functions.
float deterministicMath(const std::string &name, float a, float b);
} // namespace duck
