"""Times duckq against GNU grep and ripgrep on common queries, and compares what they find.

usage: python benchmark_grep.py --project C:/Epic/Projects/Hellfeather [--duckq path] [--runs 5]

Each row pairs a duckq query with the grep regex a person would most likely type
for the same question. GNU grep searches the top-level folders that hold the
project's tracked *.dk files (as `grep -rn ... Source` does), ripgrep every *.dk
it does not ignore, and duckq every module of the project files it finds there. Lines are compared
as (file, line) pairs; for duckq results that show code, every line shown counts.
"""
import argparse
import json
import os
from pathlib import Path
import shutil
import statistics
import subprocess
import time

QUERIES = [
    # (what, duckq arguments, grep -E regex)
    ("container code", "EnemyController", r"^EnemyController\b"),
    ("container outline", "EnemyController.", r"\bEnemyController\b"),
    ("function declarations", "Update()", r"\bUpdate\("),
    ("call sites", "FormatInt(...)", r"\bFormatInt\("),
    ("method calls", "_.Row(...)", r"\.Row\("),
    ("name: declarations and uses", "TerrainHeightAt", r"\bTerrainHeightAt\b"),
    ("string literals", '"Mardra"', r'"[^"]*Mardra'),
    ("comments", "// TODO", r"//.*TODO"),
    ("ownership moves", "_ :: _", r" :: "),
    ("handed-off ownership", "return ::_", r"return ::"),
    ("guarded duck calls", "?_.._(...)", r"\?[A-Za-z_][A-Za-z0-9_.]*\.\.\w+\("),
    ("appends to a field", "_.lines += _", r"\blines \+="),
    ("for-each loops", "for _ : _", r"\bfor [A-Za-z_]\w* : "),
    ("by signature", "_ _(QuaxelWorld&, ...)", r"\w+\(QuaxelWorld&"),
    ("fields of a type", "int [] _", r"\bint \[\] \w+"),
]


# Git Bash's programs rewrite arguments that look like paths ("//.*TODO"
# becomes "/.*TODO"); this keeps the regexes as written.
ENVIRONMENT = dict(os.environ, MSYS_NO_PATHCONV="1", MSYS2_ARG_CONV_EXCL="*")


def timed(command, cwd, runs):
    times, result = [], None
    for _ in range(runs):
        start = time.perf_counter()
        result = subprocess.run(command, cwd=cwd, capture_output=True, text=True, encoding="utf-8", errors="replace",
                                env=ENVIRONMENT)
        times.append(time.perf_counter() - start)
    return statistics.median(times), result


def grep_lines(output):
    found = set()
    for line in output.splitlines():
        path, _, rest = line.partition(":")
        number, _, _ = rest.partition(":")
        if number.isdigit():
            found.add((os.path.normpath(path.removeprefix("./")).lower(), int(number)))
    return found


def duckq_lines(output):
    found = set()
    for hit in json.loads(output or "[]"):
        path = os.path.normpath(hit["file"]).lower()
        if "code" in hit:
            found.update((path, n) for n in range(hit["firstLine"], hit["endLine"] + 1))
        else:
            found.add((path, hit["line"]))
    return found


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--project", required=True)
    parser.add_argument("--duckq", default=str(Path(__file__).resolve().parents[2] / "build" / "Release" / "duckq.exe"))
    parser.add_argument("--runs", type=int, default=5)
    parser.add_argument("--examples-only", action="store_true", help="skip the 15 standard queries")
    options = parser.parse_args()
    cwd = Path(options.project)
    grep, rg = shutil.which("grep"), shutil.which("rg")

    tracked = subprocess.run(["git", "ls-files", "*.dk"], cwd=cwd, capture_output=True, text=True).stdout.split()
    folders = sorted({path.split("/")[0] for path in tracked if "/" in path}) or ["."]

    rows = []
    for what, query, regex in [] if options.examples_only else QUERIES:
        duck_time, duck = timed([options.duckq, "--json", query], cwd, options.runs)
        duck_found = duckq_lines(duck.stdout)
        row = {"what": what, "duckq": query, "regex": regex, "duckq_s": duck_time, "duckq_n": len(duck_found)}
        if grep:
            row["grep_s"], result = timed([grep, "-rnE", "--include=*.dk", regex, *folders], cwd, options.runs)
            row["grep_n"] = len(grep_lines(result.stdout))
        if rg:
            # ripgrep is the reference for what a regex finds: the lines only
            # one side reports are where the two answers differ.
            row["rg_s"], result = timed([rg, "-n", "-g", "*.dk", "--no-heading", regex, "."], cwd, options.runs)
            rg_found = grep_lines(result.stdout)
            row["rg_n"] = len(rg_found)
            row["only_rg"] = len(rg_found - duck_found)
            row["only_duckq"] = len(duck_found - rg_found)
        rows.append(row)
        print(f"{what:28} duckq {duck_time * 1000:5.0f} ms {row['duckq_n']:5}  "
              f"grep {row.get('grep_s', 0) * 1000:5.0f} ms {row.get('grep_n', 0):5}  "
              f"rg {row.get('rg_s', 0) * 1000:5.0f} ms {row.get('rg_n', 0):5}  "
              f"rg-only {row.get('only_rg', 0):5}  duckq-only {row.get('only_duckq', 0):5}", flush=True)
    if rows:
        print(json.dumps(rows))

    # Real searches, as typed: each grep pipeline beside the duckq that answers it.
    # Both run through bash, so both pay the same shell start-up.
    duckq = options.duckq.replace("\\", "/")
    for what, folder, pipeline, query in examples(Path(options.project).parent, duckq):
        print(f"\n## {what}")
        for label, command in (("grep", pipeline), ("duckq", query)):
            took, result = timed(["bash", "-c", command], folder, options.runs)
            output = result.stdout
            print(f"{label}: {took * 1000:.0f} ms, {len(output.splitlines())} lines, {len(output)} bytes  $ {command}")
            print("    " + output.rstrip().replace("\n", "\n    "))


def examples(projects, duckq):
    hellfeather, quaxel = projects / "Hellfeather", projects / "Quaxel-Engine"
    return [
        ("Spit/Bolt set in landmarks", hellfeather,
         'grep -rn "Spit = \\|Bolt = " Source --include=*.dk | grep -i landmark | head',
         f'{duckq} Spit in "*Landmark*"; {duckq} Bolt in "*Landmark*"'),
        ("Spit set under Source/World", hellfeather,
         'grep -rn "\\.Spit = \\|Spit = " Source/World --include=*.dk | head -3',
         f'{duckq} Spit in Source/World'),
        # Finding the call to edit, before a sed by line number.
        ("calls passing fbReq last", hellfeather,
         'grep -rn "ActionSeq.*, fbReq)" Tests Source Net --include=*.dk | head',
         f'{duckq} "_(..., fbReq)"'),
        ("call sites of ApplyAndBroadcastBreak", hellfeather,
         'grep -rn "ApplyAndBroadcastBreak(" Tests Source Net --include=*.dk | head -20',
         f'{duckq} "ApplyAndBroadcastBreak(...)"'),
        ("the body of OpenNearby", quaxel,
         'grep -rn "bool OpenNearby" -A25 Source --include=*.dk | head -35',
         f'{duckq} "OpenNearby()"'),
    ]


if __name__ == "__main__":
    main()
