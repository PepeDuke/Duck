"""Builds and times the cross-language benchmarks in C++, Duck, Rust and Python.

Each benchmark lives in its own folder as <name>.cpp, <name>.dk, <name>.rs and
<name>.py,
written as close to line-for-line as the languages allow. Every program takes
one argument, a size preset (small, medium or large), and prints its results
one value per line, so the outputs can be compared byte for byte.

    python Benchmarks/run.py                      # all, medium, all languages
    python Benchmarks/run.py --size small         # quick correctness pass
    python Benchmarks/run.py --only nbody,nqueen --langs cpp,duck --repeat 5

C++ and Duck both go through the same clang at -O2, so the comparison is about
the code each frontend hands LLVM; rustc uses its own LLVM at opt-level 3.
Without --langs, a language whose toolchain is missing is skipped with a note. Times are wall-clock, best of --repeat runs,
and include process start-up.
"""

import argparse
import os
import shutil
import subprocess
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent
BUILD = HERE / "build"
LANGUAGES = ["cpp", "duck", "rust", "py"]
EXTENSIONS = {"cpp": ".cpp", "duck": ".dk", "rust": ".rs", "py": ".py"}
EXE = ".exe" if os.name == "nt" else ""


def find_tool(names, extra_dirs):
    for name in names:
        found = shutil.which(name)
        if found:
            return found
        for directory in extra_dirs:
            candidate = Path(directory) / (name + EXE)
            if candidate.exists():
                return str(candidate)
    return None


def find_duckc(explicit):
    if explicit:
        return explicit
    # Debug duckc compiles far more slowly but generates the same code.
    for config in ["Release", "RelWithDebInfo", "Debug"]:
        candidate = REPO / "build" / config / ("duckc" + EXE)
        if candidate.exists():
            return str(candidate)
    return None


def benchmarks():
    return sorted(p.name for p in HERE.iterdir() if p.is_dir() and (p / (p.name + ".dk")).exists())


def build(name, language, tools, duck_flags):
    """Returns the command line that runs the benchmark, or raises on a build failure."""
    source = HERE / name / (name + EXTENSIONS[language])
    if language == "py":
        return [tools["python"], str(source)]
    exe = BUILD / (name + "_" + language + EXE)
    if language == "cpp":
        command = [tools["clang++"], "-O2", "-std=c++17", str(source), "-o", str(exe)]
        subprocess.run(command, check=True, capture_output=True, text=True)
    elif language == "rust":
        command = [tools["rustc"], "-C", "opt-level=3", "--edition", "2021", str(source), "-o", str(exe)]
        subprocess.run(command, check=True, capture_output=True, text=True)
    else:
        ir = BUILD / (name + ".ll")
        subprocess.run([tools["duckc"], *duck_flags, str(source), "-o", str(ir)], check=True, capture_output=True, text=True)
        subprocess.run([tools["clang"], "-O2", "-Wno-override-module", str(ir), "-o", str(exe)],
                       check=True, capture_output=True, text=True)
    return [str(exe)]


def run(command, size, repeat, timeout):
    """Best wall time in seconds over repeat runs, and the output of the last run.

    An untimed warm-up run comes first: on Windows the first launch of a
    freshly linked executable is slowed by antivirus scanning."""
    subprocess.run(command + ["small"], capture_output=True, timeout=timeout)
    best = None
    output = ""
    for _ in range(repeat):
        started = time.perf_counter()
        result = subprocess.run(command + [size], capture_output=True, text=True, timeout=timeout)
        elapsed = time.perf_counter() - started
        if result.returncode != 0:
            raise RuntimeError("exit code %d\n%s" % (result.returncode, result.stderr.strip()))
        output = result.stdout.replace("\r\n", "\n").strip()
        best = elapsed if best is None else min(best, elapsed)
    return best, output


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--size", default="medium", choices=["small", "medium", "large"])
    parser.add_argument("--langs", default="", help="comma-separated subset of " + ",".join(LANGUAGES) + " (default: all available)")
    parser.add_argument("--only", default="", help="comma-separated benchmark names")
    parser.add_argument("--repeat", type=int, default=3, help="runs per program; the best time is kept")
    parser.add_argument("--timeout", type=float, default=900.0, help="seconds per run")
    parser.add_argument("--duckc", default="", help="path to duckc (default: the repo's build)")
    parser.add_argument("--duck-flag", action="append", default=[], help="extra duckc flag, e.g. --duck-flag=--sequential")
    args = parser.parse_args()

    languages = [lang for lang in (args.langs or ",".join(LANGUAGES)).split(",") if lang]
    for lang in languages:
        if lang not in LANGUAGES:
            parser.error("unknown language: " + lang)
    names = benchmarks()
    if args.only:
        wanted = args.only.split(",")
        unknown = [n for n in wanted if n not in names]
        if unknown:
            parser.error("unknown benchmark: " + ", ".join(unknown) + " (have: " + ", ".join(names) + ")")
        names = wanted

    llvm = [r"C:\Program Files\LLVM\bin"]
    tools = {
        "python": sys.executable,
        "clang": find_tool(["clang"], llvm),
        "clang++": find_tool(["clang++"], llvm),
        "duckc": find_duckc(args.duckc),
        "rustc": find_tool(["rustc"], [Path.home() / ".cargo" / "bin"]),
    }
    needed = {"cpp": ["clang++"], "duck": ["duckc", "clang"], "rust": ["rustc"], "py": []}
    for lang in list(languages):
        for tool in needed[lang]:
            if tools[tool]:
                continue
            if args.langs:
                sys.exit("cannot find %s, needed for %s" % (tool, lang))
            print("note: skipping %s, cannot find %s" % (lang, tool), file=sys.stderr)
            languages.remove(lang)
            break
    if "duck" in languages and "Debug" in tools["duckc"]:
        print("note: using the Debug duckc; build Release for faster compiles", file=sys.stderr)
    BUILD.mkdir(exist_ok=True)

    print("size: %s, best of %d, times in seconds" % (args.size, args.repeat))
    header = "%-14s" % "benchmark" + "".join("%10s" % lang for lang in languages)
    if "cpp" in languages:
        header += "".join("%12s" % (lang + "/cpp") for lang in languages if lang != "cpp")
    header += "  result"
    print(header)
    print("-" * len(header))

    failed = False
    for name in names:
        times = {}
        outputs = {}
        problems = []
        for lang in languages:
            try:
                command = build(name, lang, tools, args.duck_flag)
                times[lang], outputs[lang] = run(command, args.size, args.repeat, args.timeout)
            except subprocess.CalledProcessError as error:
                problems.append("%s build failed:\n%s" % (lang, (error.stdout + error.stderr).strip()))
            except subprocess.TimeoutExpired:
                problems.append("%s timed out" % lang)
            except RuntimeError as error:
                problems.append("%s failed: %s" % (lang, error))

        line = "%-14s" % name
        for lang in languages:
            line += "%10.3f" % times[lang] if lang in times else "%10s" % "-"
        if "cpp" in languages:
            for lang in languages:
                if lang == "cpp":
                    continue
                if lang in times and "cpp" in times and times["cpp"] > 0:
                    line += "%11.2fx" % (times[lang] / times["cpp"])
                else:
                    line += "%12s" % "-"
        distinct = set(outputs.values())
        if len(distinct) > 1:
            problems.append("outputs differ:\n" + "\n".join(
                "  %s: %s" % (lang, outputs[lang].replace("\n", " ")) for lang in outputs))
        line += "  " + ("ok" if not problems else "FAIL")
        print(line, flush=True)
        for problem in problems:
            failed = True
            print("    " + problem.replace("\n", "\n    "))

    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
