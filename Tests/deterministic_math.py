"""Deterministic float Math: the emitted IR and duckc's compile-time evaluator
must give identical bits, at every optimization level, and stay accurate.

The IR functions duckc emits are lifted out of a compiled program and run
over a sweep of float inputs. duck_math_eval runs the compile-time versions
over the same inputs. With --coremath (a CORE-MATH checkout), the results are
also compared with its correctly rounded functions to measure accuracy.

With --emcc and --node the functions duckc emits for wasm64 run in Node too,
and must give the same bits as the native ones; so must the vector,
quaternion and matrix methods. That is what browser clients and the server
agree on."""
import argparse
from pathlib import Path
import re
import subprocess
import sys
import tempfile

parser = argparse.ArgumentParser()
parser.add_argument('--compiler', required=True)
parser.add_argument('--clang', required=True)
parser.add_argument('--eval', required=True, help='the duck_math_eval executable')
parser.add_argument('--coremath', help='CORE-MATH source root, for an accuracy report')
parser.add_argument('--step', type=int, default=4093, help='stride through all 2^32 float bit patterns')
parser.add_argument('--pairs', type=int, default=1000000, help='random pairs for two-argument functions')
parser.add_argument('--max-ulp', type=int, default=2, help='accuracy limit against CORE-MATH')
parser.add_argument('--emcc', help='Emscripten emcc, to check that wasm64 gives the same bits')
parser.add_argument('--node', help='Node, to run the wasm64 checks')
args = parser.parse_args()

FUNCTIONS = {'Sin': 1, 'Cos': 1, 'Tan': 1, 'Asin': 1, 'Acos': 1, 'Atan': 1, 'Atan2': 2, 'Sinh': 1, 'Cosh': 1,
             'Tanh': 1, 'Exp': 1, 'Exp2': 1, 'Log': 1, 'Log2': 1, 'Log10': 1, 'Pow': 2, 'Cbrt': 1, 'Hypot': 2}
# Accuracy is checked where results are meaningful: Sin, Cos and Tan are only
# accurate for |x| < 2^20 and return NaN from 2^30 (see DeterministicMath.h).
TRIG_LIMIT = 0x49800000  # 2^20 as float bits

HARNESS = r'''
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
%(declarations)s
typedef float (*F1)(float);
typedef float (*F2)(float, float);
static float fromBits(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static uint32_t toBits(float f) { uint32_t u; memcpy(&u, &f, 4); return (u & 0x7FFFFFFFu) > 0x7F800000u ? 0x7FC00000u : u; }
static const uint32_t Specials[] = {0x00000000u, 0x80000000u, 0x7F800000u, 0xFF800000u, 0x7FC00000u, 0x3F800000u,
                                   0xBF800000u, 0x3F000000u, 0x40490FDBu, 0x3FC90FDBu, 0x00000001u, 0x007FFFFFu,
                                   0x7F7FFFFFu, 0x40000000u, 0xC0400000u, 0x4B800000u, 0xBE800000u, 0x42B17218u};
static uint64_t hash, count, worst, above, worstInput, worstInput2;
static int64_t ordered(uint32_t u) { return (u & 0x80000000u) ? -(int64_t)(u & 0x7FFFFFFFu) : (int64_t)u; }
static void compare(float mine, float good, uint32_t a, uint32_t b, int check) {
  uint32_t m = toBits(mine), g = toBits(good);
  for (int i = 0; i < 4; ++i) hash = (hash ^ ((m >> (8 * i)) & 0xFFu)) * 1099511628211ull;
  ++count;
  if (!check) return;
  uint64_t d;
  if (m == g) d = 0;
  else if (m == 0x7FC00000u || g == 0x7FC00000u) d = 1000000000ull;
  else { int64_t x = ordered(m) - ordered(g); d = (uint64_t)(x < 0 ? -x : x); }
  if (d > %(maxulp)d) ++above;
  if (d > worst) { worst = d; worstInput = a; worstInput2 = b; }
}
static void run1(const char *name, F1 f, F1 ref, uint64_t step, uint32_t limit) {
  hash = 1469598103934665603ull; count = worst = above = 0;
  for (uint64_t u = 0; u < 0x100000000ull; u += step) {
    uint32_t a = (uint32_t)u;
    compare(f(fromBits(a)), ref ? ref(fromBits(a)) : 0.0f, a, 0, ref && (a & 0x7FFFFFFFu) < limit);
  }
  for (size_t i = 0; i < sizeof Specials / 4; ++i)
    compare(f(fromBits(Specials[i])), ref ? ref(fromBits(Specials[i])) : 0.0f, Specials[i], 0,
            ref && (Specials[i] & 0x7FFFFFFFu) < limit);
  printf("%%s %%llu %%016llx %%llu %%llu %%08x %%08x\n", name, (unsigned long long)count, (unsigned long long)hash,
         (unsigned long long)worst, (unsigned long long)above, (unsigned)worstInput, (unsigned)worstInput2);
}
static void run2(const char *name, F2 f, F2 ref, uint64_t pairs) {
  hash = 1469598103934665603ull; count = worst = above = 0;
  uint64_t state = 0x9E3779B97F4A7C15ull;
  for (uint64_t i = 0; i < pairs; ++i) {
    state = state * 6364136223846793005ull + 1442695040888963407ull;
    uint32_t a = (uint32_t)(state >> 32), b = (uint32_t)state;
    compare(f(fromBits(a), fromBits(b)), ref ? ref(fromBits(a), fromBits(b)) : 0.0f, a, b, ref != 0);
  }
  for (size_t i = 0; i < sizeof Specials / 4; ++i)
    for (size_t j = 0; j < sizeof Specials / 4; ++j)
      compare(f(fromBits(Specials[i]), fromBits(Specials[j])),
              ref ? ref(fromBits(Specials[i]), fromBits(Specials[j])) : 0.0f, Specials[i], Specials[j], ref != 0);
  printf("%%s %%llu %%016llx %%llu %%llu %%08x %%08x\n", name, (unsigned long long)count, (unsigned long long)hash,
         (unsigned long long)worst, (unsigned long long)above, (unsigned)worstInput, (unsigned)worstInput2);
}
int main(void) {
%(calls)s
  return 0;
}
'''


# Every method of the built-in vector, quaternion, rotation and matrix types,
# over a sweep of inputs, printing the exact bits of every result. Native and
# wasm64 must print the same. A NaN prints as "nan": its payload is not part
# of the result (x86 and wasm make different ones).
NATIVE_SWEEP = 600
NATIVE_PROGRAM = '''Out
#{
    F(float x)
    {
        uint32 bits = Bits(x)
        if (bits & (uint32)2147483647) > (uint32)2139095040
            Print("nan")
        else
            Print(bits)
    }
    D(double x)
    {
        if x != x
            Print("nan")
        else
            Print(Bits(x))
    }
    V(vec3 v)
    {
        F(v.X)
        F(v.Y)
        F(v.Z)
    }
    Q(quat q)
    {
        F(q.X)
        F(q.Y)
        F(q.Z)
        F(q.W)
    }
    R(rot r)
    {
        F(r.Pitch)
        F(r.Yaw)
        F(r.Roll)
    }
    M3(mat3 m)
    {
        for c : 0...2 | r : 0...2
            F(m[c][r])
    }
    M4(mat4 m)
    {
        for c : 0...3 | r : 0...3
            F(m[c][r])
    }
    DM3(dmat3 m)
    {
        for c : 0...2 | r : 0...2
            D(m[c][r])
    }
}

Main(string [] args)
{
    // args.Len is 0, but unknown to the compiler: nothing folds at compile time.
    float zero = (float)args.Len
    for i : 0; i < SWEEP; i++
    {
        float t = zero + (float)(i - SWEEP / 2) * 0.0137
        float s = t * 23.0
        vec3 v = vec3(t, 2.0 - t, 3.0 + s)
        vec3 w = vec3(1.0 + s, t, 0.5 - t)
        dvec3 dv = dvec3((double)t, 2.0, (double)s)
        Out.F(v.Length())
        Out.F(v.Dot(w))
        Out.V(v.Cross(w))
        Out.V(v.Lerp(w, t))
        Out.F(Math.Distance(v, w))
        Out.D(dv.Length())
        vec3 n = v
        n.Normalize()
        Out.V(n)
        quat a = quat.FromEuler(t, 0.7 + s, 0.2 - t)
        quat b = quat.FromAxisAngle(w, s)
        quat c = quat.FromEuler(rot(0.1, s, t))
        Out.V(a.Rotate(v))
        Out.Q(a.Slerp(b, t * 0.5 + 0.5))
        Out.R(a.ToEuler())
        Out.M3(a.ToMat3())
        Out.M4(a.ToMat4())
        Out.Q(a.Conjugate())
        Out.Q(a.Inverse())
        Out.Q(a * b * c)
        rot r = rot(s, 0.5 - t, t * 3.0)
        Out.Q(r.ToQuat())
        Out.V(r.Rotate(v))
        Out.M4(r.ToMat4())
        mat4 m = b.ToMat4()
        m[3][0] = s
        m[3][1] = t
        Out.M4(m.Inverse())
        Out.F(m.Determinant())
        Out.M4(m.Transpose())
        dmat3 dm = dmat3((double)s)
        dm[0][1] = (double)t
        Out.DM3(dm.Inverse())
    }
}
'''.replace('SWEEP', str(NATIVE_SWEEP))


def run(*command):
    result = subprocess.run([str(c) for c in command], capture_output=True, text=True, timeout=3600)
    if result.returncode:
        sys.exit(f'{command[0]} failed:\n{result.stdout}\n{result.stderr}')
    return result.stdout


with tempfile.TemporaryDirectory(prefix='duck detmath ') as directory:
    root = Path(directory)
    # One program that calls every function, so duckc emits every definition.
    lines = ['Main()', '{', '    float a = 0.5', '    float b = 2.0']
    for name, arity in FUNCTIONS.items():
        lines.append(f'    Print(Math.{name}(a{", b" if arity == 2 else ""}))')
    lines.append('}')
    (root / 'all.dk').write_text('\n'.join(lines) + '\n')

    # The math functions out of duckc's IR for `target`, as dm_<name>.
    def lift(target, output):
        run(args.compiler, '--target', target, root / 'all.dk', '-o', root / f'all-{target}.ll')
        ir = (root / f'all-{target}.ll').read_text()
        lifted = ['declare double @llvm.sqrt.f64(double)']
        # Constant tables the functions load from.
        lifted += re.findall(r'^@"duck\.math\..*$', ir, re.M)
        for name in FUNCTIONS:
            symbol = 'duck.math.' + name.lower()
            match = re.search(r'define internal float @' + re.escape(symbol) + r'\(.*?\n}\n', ir, re.S)
            if not match:
                sys.exit(f'{symbol} was not emitted')
            lifted.append(match.group(0).replace(f'define internal float @{symbol}', f'define float @dm_{name.lower()}'))
        output.write_text('\n'.join(lifted) + '\n')

    lift('native', root / 'math.ll')

    declarations, calls = [], []
    for name, arity in FUNCTIONS.items():
        low = name.lower()
        params = 'float' if arity == 1 else 'float, float'
        declarations.append(f'float dm_{low}({params});')
        if args.coremath:
            declarations.append(f'float cr_{low}f({params});')
        ref = f'cr_{low}f' if args.coremath else '0'
        if arity == 1:
            limit = TRIG_LIMIT if name in ('Sin', 'Cos', 'Tan') else 0x80000000
            calls.append(f'  run1("{name}", dm_{low}, {ref}, {args.step}ull, 0x{limit:08x}u);')
        else:
            calls.append(f'  run2("{name}", dm_{low}, {ref}, {args.pairs}ull);')
    (root / 'harness.c').write_text(HARNESS % {'declarations': '\n'.join(declarations), 'calls': '\n'.join(calls),
                                               'maxulp': args.max_ulp})

    references = []
    if args.coremath:
        for name in FUNCTIONS:
            source = Path(args.coremath) / 'src' / 'binary32' / name.lower() / f'{name.lower()}f.c'
            obj = root / f'cr_{name.lower()}.o'
            run(args.clang, '-O2', '-c', '-w', source, '-o', obj)
            references.append(obj)

    results = {}
    for level in ('-O0', '-O2'):
        exe = root / f'harness{level}.exe'
        run(args.clang, level, '-w', root / 'harness.c', root / 'math.ll', *references, '-o', exe)
        for line in run(exe).splitlines():
            name, count, digest, worst, above, worst_a, worst_b = line.split()
            results.setdefault(name, {})[level] = (int(count), digest, int(worst), int(above), worst_a, worst_b)

    failures = []

    # Vectors, quaternions, rotations and matrices must use nothing but IEEE
    # arithmetic, sqrt, fabs and the functions above: no call into a platform
    # math library and no fast-math flag anywhere.
    (root / 'native.dk').write_text(NATIVE_PROGRAM)
    run(args.compiler, root / 'native.dk', '-o', root / 'native.ll')
    native = (root / 'native.ll').read_text()
    for pattern in (r'@llvm\.(sin|cos|tan|exp|exp2|log|log2|log10|pow|fma|fmuladd)\.',
                    r'@"?(sin|cos|tan|asin|acos|atan|atan2|sinh|cosh|tanh|exp|exp2|log|log2|log10|pow|cbrt|hypot)f?"?\(',
                    r'(fast|reassoc|contract|afn|arcp|nnan|ninf|nsz)'):
        found = sorted(set(m.group(0) for m in re.finditer(pattern, native)))
        if found:
            failures.append(f'vector, quaternion or matrix code is not deterministic: {", ".join(found)}')
    used = set(re.findall(r'@"?duck\.math\.(\w+)', native))
    print(f'native   vec/quat/rot/mat methods use only IEEE arithmetic and duck.math ({", ".join(sorted(used))})')

    for name, arity in FUNCTIONS.items():
        o0, o2 = results[name]['-O0'], results[name]['-O2']
        count, digest = run(args.eval, name, args.step, args.pairs).split()
        same = o0[:2] == o2[:2] == (int(count), digest)
        report = f'{name:6} {o0[0]:>9} inputs  -O0/-O2/compile-time identical: {"yes" if same else "NO"}'
        if args.coremath:
            report += f'  worst {o0[2]} ulp at {o0[4]} {o0[5] if arity == 2 else ""}  above {args.max_ulp} ulp: {o0[3]}'
            if o0[3]:
                failures.append(f'{name}: {o0[3]} results more than {args.max_ulp} ulp from CORE-MATH')
        print(report)
        if not same:
            failures.append(f'{name}: runtime and compile-time results differ')

    # The vector, quaternion, rotation and matrix methods give the same bits
    # at -O0 and -O2.
    outputs = {}
    for level in ('-O0', '-O2'):
        exe = root / f'native{level}.exe'
        run(args.clang, level, '-Wno-override-module', root / 'native.ll', '-o', exe)
        outputs[level] = run(exe)
    expected = outputs['-O0']
    values = len(expected.splitlines())
    same = outputs['-O2'] == expected and values == NATIVE_SWEEP * 125
    print(f'native   vec/quat/rot/mat: {values} results, -O0/-O2 bit-identical: {"yes" if same else "NO"}')
    if not same:
        failures.append('vector, quaternion or matrix results differ between -O0 and -O2')

    if args.emcc and args.node:
        # wasm64: duckc's wasm64 code, built by emcc and run in Node, must
        # give the native bits, at both levels.
        lift('wasm64', root / 'math-wasm64.ll')
        web = {}
        for level in ('-O0', '-O2'):
            script = root / f'harness{level}.js'
            run(args.emcc, '-sMEMORY64', level, '-w', root / 'harness.c', root / 'math-wasm64.ll', '-o', script)
            for line in run(args.node, script).splitlines():
                name, count, digest = line.split()[:3]
                web.setdefault(name, {})[level] = (int(count), digest)
        for name in FUNCTIONS:
            same = web[name]['-O0'] == web[name]['-O2'] == results[name]['-O0'][:2]
            print(f'{name:6} wasm64 -O0/-O2 identical to native: {"yes" if same else "NO"}')
            if not same:
                failures.append(f'{name}: wasm64 results differ from native')
        # The vector, quaternion, rotation and matrix methods: the same bits.
        run(args.compiler, '--target', 'wasm64', root / 'native.dk', '-o', root / 'native-wasm64.ll')
        for level in ('-O0', '-O2'):
            script = root / f'native{level}.js'
            run(args.emcc, '-sMEMORY64', '-sEXIT_RUNTIME=1', level, '-w', root / 'native-wasm64.ll', '-o', script)
            same = run(args.node, script) == expected
            print(f'wasm64 {level} vec/quat/rot/mat: {values} results bit-identical to native: {"yes" if same else "NO"}')
            if not same:
                failures.append(f'vector, quaternion or matrix results differ on wasm64 at {level}')
    if failures:
        sys.exit('\n'.join(failures))
