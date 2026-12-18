# Cross-language benchmarks

CPU-bound programs written in C++, Duck, Rust and Python, kept as close to
line-for-line as the languages allow. Each folder holds `<name>.cpp`,
`<name>.dk`, `<name>.rs` and `<name>.py`. Every program takes one size preset (`small`,
`medium` or `large`; `medium` by default) and prints one value per line, so the
runner can check that they all agree.

| Benchmark | Source | What it stresses |
| --- | --- | --- |
| `nbody` | Benchmarks Game | double math, array of structs, `sqrt` |
| `spectralnorm` | Benchmarks Game | nested double loops, int-to-double conversion, calls |
| `fannkuch` | Benchmarks Game | small int arrays, data-dependent loops and branches |
| `binarytrees` | Benchmarks Game | one heap allocation per node, ownership, recursion |
| `mandelbrot` | Benchmarks Game (counts points instead of writing a bitmap) | scalar floating point, early-exit loop |
| `nqueen` | attractivechaos/plb2 | integer bit operations, recursion |
| `matmul` | attractivechaos/plb2 | i-k-j matrix product on flat arrays |
| `sieve` | Sieve of Eratosthenes | large `bool` array, strided writes |
| `collatz` | longest Collatz chain | 64-bit integer arithmetic, branches |

## Running

```powershell
python Benchmarks/run.py --size small                          # quick correctness pass
python Benchmarks/run.py --size large --langs cpp,duck,rust   # compiled comparison
python Benchmarks/run.py --only nbody,sieve --repeat 5
python Benchmarks/run.py --size large --langs cpp,duck --duck-flag=--sequential
```

C++ and Duck go through the same clang at `-O2` (`duckc` emits LLVM IR and clang
compiles it), so the comparison is about the code each frontend produces. Rust is built
with `rustc -C opt-level=3`, its own LLVM, and keeps its bounds checks on
indexing, as Duck does. A language whose toolchain is missing is skipped
unless `--langs` names it. Times
are wall-clock, best of `--repeat` runs after one untimed warm-up, and include
process start-up. `medium` is sized for Python (seconds to tens of seconds);
use `large` to compare the compiled languages. The runner exits non-zero if a build fails
or the outputs differ.

## Writing a benchmark

- Keep all versions structurally identical: same functions, same loops,
  same evaluation order for floating-point expressions.
- Print with one value per line. Doubles print like C's `%g` everywhere
  (`printf("%g\n", x)`, `print("%g" % x)`, Duck's `Print`, and a `format_g`
  helper at the bottom of each Rust file that prints doubles).
- Duck cannot parse numbers from text yet, so the size comes from a preset
  name matched in `SizeFor`.
- In Duck, a decimal literal inside arithmetic is a `float` even next to a
  `double` (`d * 0.1` loses precision). Put inexact constants in a named
  `double` local first, as `nbody` does with `dt` and `daysPerYear`.
- Duck's `pair` uses a hash index and preserves insertion order. Removing
  an entry shifts its successors, so account for ordering when comparing
  removal with an unordered map.
