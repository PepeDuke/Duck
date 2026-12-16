# Duck project build tool

The build tool owns `.dkp` project files, source discovery, module selection,
dependency ordering, object compilation, and linking. The compiler does not
read project files. The tool is a C++17 executable named `duck`, built alongside
`duckc` by CMake. Building Duck projects requires `duckc` and Clang. Commands run
as argument arrays without a shell. TOML parsing uses vendored toml++ v3.4.0
(`vendor/tomlplusplus`, MIT license); configuring and building needs no downloads.

From the repository root on Windows:

```powershell
cmake -S . -B build
cmake --build build --config Debug
.\duck.cmd build Examples\Projects\Modular\Modular.dkp
.\Examples\Projects\Modular\.duck\build\debug\ModularDemo.exe
```

The executable prints `42`. Invoke the build tool directly with
`build/Debug/duck.exe build path/to/project.dkp` on Windows, or
`build/duck build path/to/project.dkp` with a single-configuration Unix build.
`duck.cmd` (Windows) and `./duck` (Linux) search `build/Release`, `build/Debug`
and `build` for the executable. The tool runs on Windows and Linux.
The project reader (`Project.h`) is shared with [duckq](../Tools/Query/README.md),
which searches a project's code, so both see the same modules and files.

### Float math stays exact

Every build keeps float math IEEE, so every machine computes the same bits
(multiplayer simulation, replays, state hashes). The profiles use only `-O0`
and `-O2`, and a project file cannot pass compiler options. `duck build` and
`duck test` also refuse to run when the environment would add an option that
reorders, fuses, approximates or flushes float math. That means
`CCC_OVERRIDE_OPTIONS` for clang, and `EMCC_CFLAGS` for a wasm64 build: for
example `-ffast-math`, `-Ofast`, `-ffp-contract=fast`, `-fassociative-math`
or `-fdenormal-fp-math=preserve-sign`. Options that keep it exact, such as
`-fno-fast-math` or `-ffp-contract=off`, are fine.

## Building for Linux

On Linux, `native` builds Linux programs. They link with lld, which reads the
libraries duckc names in each object (the C math library, the Net runtime), so
the tool passes `-fuse-ld=lld`. Install lld with clang (apt.llvm.org's
`llvm.sh` does); the tool also finds clang as `clang-18` to `clang-30`.

From Windows (or from Linux on another CPU), `--target linux` (x86-64) and
`--target linux-arm64` build Linux programs with the same clang, a Linux
sysroot and lld, so a team on Windows builds its Linux servers without leaving
Windows:

```powershell
wsl sh Tools/linux-sysroot.sh build/linux-sysroot.tar.gz   # once, on the Linux the programs run on (or older)
.\duck.cmd build Server.dkp --target linux --sysroot C:/sysroots/x86_64-linux --profile release
```

The program lands in `.duck/build/linux/<profile>/`, beside the target's own
objects and interfaces. The sysroot comes from `--sysroot`, else
`[toolchain].linux_sysroot` (`linux_arm64_sysroot`) relative to the project,
else the `DUCK_LINUX_SYSROOT` (`DUCK_LINUX_ARM64_SYSROOT`) environment
variable. A program that uses `Net` also needs the Linux Net runtime:
configure Duck with `-DDUCK_LINUX_SYSROOTS=C:/sysroots/x86_64-linux` (a
semicolon-separated list, one per CPU) and the build puts
`linux-<cpu>/libduck_net.a` beside duckc, where `duck build` finds it and
passes it to duckc as `--runtime net=PATH`. `Crypto`, `DB`, `Http` and `Json`
work the same way, each with its own `libduck_<name>.a`. `duck test` always
builds for the system it runs on.

## Building for a browser

Activate an Emscripten SDK with Memory64 support (tested with 7.0.0), then run
the normal project build with a target:

```powershell
.\duck.cmd build Examples\Projects\Modular\Modular.dkp --target wasm64
```

Serve the project's `.duck/build/wasm64/debug/` directory over HTTP and open
`ModularDemo.html` in a browser with Memory64 support. Deploy the HTML, JS,
and Wasm files together. Use `--profile release` for an optimized build.
What the program asks of the page goes in the project's `[web]` table:

```toml
[web]
jspi = true            # Duck code may wait for the browser, as Http's Wait does
memory = "128MB"       # at the start; emcc's default is 16MB
memory_growth = true   # more as needed; always on in a program that uses Crypto,
                       # unless this is false
max_memory = "8GB"     # needs memory_growth; emcc's default is 2GB
stack = "16MB"         # emcc's default is 64KB
runtime_methods = ["FS"] # Emscripten JavaScript that the page's own scripts call
```

Every key is optional, and sizes are multiples of 64KB in `KB`, `MB` or `GB`.
A referenced project's settings apply too: of several, the largest size and
anything one of them turns on. The project's own setting wins over those.
Options in the `EMCC_CFLAGS` environment variable still reach every emcc
command, and changing them builds again.

The default target is `native`. Each target keeps its own objects and module
interfaces. For a custom SDK location use `--emcc PATH` or `[toolchain].emcc`.

The web target uses 8-byte pointers, Duck's usual string encodings and ownership
rules, and the compiler's sequential schedule. Parallel branches retain their
safety checks and joins. The browser provides WebTransport sessions, bidirectional streams and
datagrams through `Net.ConnectWebTransport(url)`. The build links the Duck and
JavaScript bindings for modules that use them. `Http` requests run over the
browser's `fetch`. A standard library's C side (`Json`, `Crypto`) is compiled
by emcc the first time a build needs it and kept in the output folder's
`libraries`. Keep the `web` folder beside `duckc` when moving the toolchain: it
holds each library's web build. `file` and the
`file.Remove`, `file.MakeFolder` and `file.List` functions work on the page's
in-memory file system. Worker threads, native sockets, and the project test
runner currently require the native target. External C functions need implementations built
for the Emscripten wasm64 ABI.

The [WebTransport echo example](../Examples/Projects/WebTransport/Client.dk)
uses a bidirectional stream and a datagram on the same session. To exercise
both against a local HTTP/3 server, activate the SDK and run the browser
integration test with a Python environment containing `aioquic`:

```powershell
python Tests/WebTransport/browser.py --builder build/Debug/duck.exe --compiler build/Debug/duckc.exe --browser "C:/Program Files/Google/Chrome/Application/chrome.exe"
```

The test starts its own loopback server, creates a short-lived certificate for
that endpoint, and runs Chromium in a temporary profile.

To test a **Windows x64 Duck server** against the wasm64 client, run the
cross-target fixture with x64 CPython, its matching development import library
(`libs/pythonXY.lib`), and `aioquic` installed in that Python environment:

```powershell
python Tests/WebTransport/windows_peer.py --builder build/Debug/duck.exe --compiler build/Debug/duckc.exe --browser "C:/Program Files/Google/Chrome/Application/chrome.exe"
```

The fixture builds both targets in release mode and launches the native
[Windows server](../Tests/WebTransport/WindowsServer.dk). Duck owns the UDP
socket, computes the stream reply after FIN, and handles the datagram.
Embedded aioquic supplies TLS and HTTP/3 framing inside the server process.
The test requires both the browser result and a clean server exit with the
expected request counts.

## Project format

`.dkp` files contain TOML, with schema version 1:

```toml
version = 1

[project]
name = "Game"
entry = "app"
build_dir = ".duck/build" # optional

[modules.core]
sources = ["src/core/**/*.dk"]

[modules.app]
# {system} is Windows, Linux or Web: the target's system.
sources = ["src/app/**/*.dk", "src/platform/{system}/*.dk"]
depends = ["core"]

[modules.editor]
sources = ["src/editor/**/*.dk"]
depends = ["core"]
enabled = false

# Optional tool overrides:
# [toolchain]
# compiler = "duckc"
# clang = "clang"
# linux_sysroot = "../sysroots/x86_64-linux"       # for --target linux
# linux_arm64_sysroot = "../sysroots/aarch64-linux" # for --target linux-arm64

# Optional native link inputs; also allowed in individual module tables:
# [link]
# library_paths = ["native/lib"]
# libraries = ["example", "native/support.lib"]

# Optional for --target wasm64 (see Building for a browser):
# [web]
# memory = "128MB"
```

Paths/globs are relative to the project file. `{system}` in a source pattern
becomes the folder name of the target's system (`Windows`, `Linux` or `Web`),
so one project file picks each system's own code, as with
`Source/Platform/Native/{system}/Process.dk`. Bare tool names resolve through
PATH; tool paths resolve relative to the project. `--compiler` and `--clang`
override them, with relative paths interpreted from the working directory.
Without settings the tool tries PATH, the build-tool executable's directory,
this repository's compiler build folders, and the usual Windows LLVM installation.

The entry module must define `Main`; other modules cannot. All enabled modules
are built and linked, even if not reachable from the entry module. Dependencies
must exist, be enabled, and form an acyclic graph. Modules cannot depend on the
entry module. Unknown keys, invalid types, duplicate list entries, unmatched
source patterns, and source files assigned to multiple selected modules are
rejected. Files within a module are sorted and deduplicated; only `.dk` source
files are accepted. Disabled modules need not have sources present, but their
declared dependency graph must still be valid.

## Build flags and profiles

`[defines]` lists a project's flags, which its sources test with `#if`:

```toml
[defines]              # every flag and its default, which is also what release uses
CHEATS = false
DEV_CONSOLE = false
LOG_LEVEL = 1

[defines.debug]        # what debug changes
CHEATS = true
DEV_CONSOLE = true
LOG_LEVEL = 3

[defines.playtest]     # a profile of your own: release, but with cheats
CHEATS = true
```

```powershell
.\duck.cmd build Game.dkp                                  # debug
.\duck.cmd build Game.dkp --profile release
.\duck.cmd build Game.dkp --profile playtest
.\duck.cmd build Game.dkp --profile release --define CHEATS=true
```

- A value is `true`, `false`, an integer or text. Every profile and `--define`
  must keep the type of the default.
- A profile starts from `[defines]` and changes only what it lists. `--define`,
  which may be repeated, comes last. Neither can name a flag that `[defines]`
  does not have, so a misspelled one is an error.
- `[defines.<name>]` adds a profile, even when empty. Only `debug` builds with
  `-O0`; every other profile is optimized like `release`. Each has its own
  output folder, `<build_dir>/<profile>`.
- Flags work only in `#if` and `#define`. A source file may not `#define` the
  name of a flag, so it cannot override the project.
- Flags belong to the project that lists them. A referenced project has its
  own, resolved for the same profile; one without that profile uses its
  defaults. `--define` reaches only the project being built.
- Changing a flag rebuilds the modules of its project and those that depend on
  them. `duck test` takes the same options, and `duckq` searches the code of a
  debug build.

Project files of one program can share their flags. `include` names a TOML file,
relative to the project file, that holds only `[defines]` tables. The project
file can add flags and profiles, but not set a value the included file sets:

```toml
version = 1
include = "Game.flags.toml"
```

## Separate modules and selection

```powershell
# Build core and its dependency closure as objects, without a final executable:
.\duck.cmd build Examples\Projects\Modular\Modular.dkp --module core

# Include the optional metrics module:
.\duck.cmd build Examples\Projects\Modular\Modular.dkp --enable metrics

# Build the optional module alone with optimization:
.\duck.cmd build Examples\Projects\Modular\Modular.dkp --module metrics --enable metrics --profile release

# Omit metrics from an executable build:
.\duck.cmd build Examples\Projects\Modular\Modular.dkp --disable metrics
```

`--enable` and `--disable` are repeatable and do not edit the manifest. A module
cannot appear in both. Disabled required dependencies produce an error, rather
than being silently enabled. Disable the dependent module too, or change its
implementation/declarations. The entry module must be enabled for a full build.
`--module` builds only the selected module and dependencies, and never links an
executable, even when selecting the entry module.

Each module produces `<module>.ll` and `<module>.o`, and a library module also
`<module>.dki` (see below). Linking uses the selected
object list, never a wildcard of output files. Disabled artifacts may remain
on disk but are excluded. Outputs live under `<build_dir>/debug` or
`<build_dir>/release`, or the folder of another [profile](#build-flags-and-profiles).
`debug` selects `-O0` and the others `-O2`; source-level debug
information is not implemented. Temporary artifacts are published only after
the requested compilation/link operations succeed. A failed build returns
nonzero and preserves previous successful artifacts, which are not new results.

## Interfaces and native libraries

Code can call its own module's functions and its **direct** dependencies'
functions. Transitive dependencies are linked but not implicitly imported.
Currently all top-level functions are exported in the existing shared Duck
symbol namespace; names must be unique across linked modules. Static container
groups can qualify functions (for example `Math.Add`), including calls through
module dependencies. Build-module names do not implicitly qualify symbols.
Public/private exports and module-specific visibility remain future work.

The compiler accepts `--library` to omit the entry wrapper and repeated
`--dependency path.dk` options to read signatures without lowering dependency
bodies. The build tool compiles those bodies into their own module objects.

Compiling a library module also writes `<module>.dki`, an interface file:
the module's preprocessed tokens with the function bodies emptied that no
importer reads (it keeps those that return a pointer, take a heap pointer by
value, or contain markup, since importers derive ownership, escape and field
facts from them). It records a key covering the compiler binary, the module's
source paths and text, and its dependencies' keys. When the published
interface's key matches, a dependent compiles with `--import <module>.dki`
instead of the module's sources, which skips lexing them and parsing most of
them; the build prints how many interfaces were up to date. A stale or missing
interface is never waited for: the dependent reads the sources, and the
module's own compile publishes a fresh interface for the next build.

Every module also gets a `<module>.dkqi`, which only [duckq](../Tools/Query/README.md)
reads: what it keeps about each source file, so a query after a build need not
parse them (`duckc --query-facts`).
Distributing libraries without sources is future work.

Builds are incremental. Each compiled module also publishes `<module>.stamp`,
and the executable `<name>.stamp`, recording a key of everything the output
was built from: the module's interface key (its sources and flags, its dependencies'
keys, and the compiler), clang and the options `CCC_OVERRIDE_OPTIONS` or
`EMCC_CFLAGS` add to it, the target's standard libraries, the optimization level, and whether it is the
entry module; for the link, every object's key, the link flags, the identity
of library files given by path, the `[web]` settings, and clang. A module whose outputs and stamp
match is skipped, and the link is skipped when every module was and the
executable's stamp matches. A change to a module rebuilds it and every module
that depends on it, directly or not. The build prints how many modules were up
to date. Deleting the build directory forces a full rebuild.

`libraries` accepts linker names (`example` becomes `-lexample`) or explicit
`.lib`, `.a`, `.so`, `.dylib`, `.o`, or `.obj` paths. `library_paths` supplies
search directories. Objects precede module libraries in dependent-first order;
project-wide libraries come last. Explicit files/directories are checked before
building. Native APIs are exposed using the compiler's bodyless `extern "C"` declarations,
optionally with a `= "symbol"` alias. See [native calls](../Compiler/README.md#native-api-calls-and-opaque-handles)
for supported types and ABI limits. Linking alone does not infer declarations.

This is build-time modularity. Enabling a module includes code but does not
automatically register or execute it. Runtime plugin discovery, stable ABI,
lifecycle hooks, and dynamic unloading need a separate design. Incremental
caching, package downloads, and distribution commands are not yet implemented;
each invocation recompiles its selected modules.

`duck build` compiles modules concurrently, up to one per CPU, and links once
they all succeed. Output still appears in build order and stops at the first
failing module, as in a serial build. `duck test` likewise compiles missing
test and dependency objects concurrently.

## Running Duck tests

`duck test` builds and runs the `T{ }` tests of a project without touching the
program's own build output:

```powershell
.\duck.cmd test path\to\project.dkp
.\duck.cmd test path\to\project.dkp --module core
.\duck.cmd test path\to\project.dkp --filter Inventory --filter Combat
.\duck.cmd test path\to\project.dkp --exclude SlowWorld --fast
.\duck.cmd test path\to\project.dkp --failed
.\duck.cmd test path\to\project.dkp --list
.\duck.cmd test path\to\project.dkp --slowest 10 --opt-deps
```

Each module with tests becomes its own executable,
`<build_dir>/<profile>/tests/<project>.<module>.test[.exe]`: that module's test
build linked with the ordinary objects of its dependencies. Those executables can
also be run directly, with `--list` and name filters. Library projects work the
same way, and the entry module's `Main` is not called. By default, `duck test`
runs only modules declared in the given `.dkp` file; pass `--include-references`
(or `--module <id>`) to test modules from referenced library projects. `--filter`
selects tests whose stable name contains the text, and `--exclude` removes tests
whose name contains the text (both may be repeated). `--failed` re-runs only
tests that failed in previous runs (tracked in `<project>.<module>.failed`,
merged across runs and pruned when fixed or removed; exits `0` when no prior
failures exist). `--max-ms N` runs only tests whose cached duration is at most
`N` ms plus uncached/new tests, and `--fast` is shorthand for `--max-ms 500`.
`--module`, `--enable`, `--disable`, `--profile`, `--compiler`, and `--clang`
behave as they do for `duck build`.

Duck runs up to `cores - 1` persistent worker processes (`--worker`) within each
module by default (keeping one core free for the system; minimum 1). Use
`--jobs N` to choose the worker count. Workers stay alive across cases (saving
process-creation overhead and allowing shared read-only state or container
`SetupOnce()` / `TeardownOnce()` hooks inside `T{ }`), and if a test traps or
crashes, the runner reports the crash and transparently respawns a fresh worker
for the remaining cases. Pass `--isolate` to force a fresh process per case when
debugging suspected static-state leaks. Per-case timings are cached in
`<project>.<module>.timings` so subsequent runs dispatch the slowest cases first
(longest-processing-time-first) to avoid tail latency; pass `--slowest N` to
print the N slowest cases after each module. The runner prints the output of
each case together as it finishes and reports failures in the module total. Use
`--jobs 1` for serial execution when tests depend on shared files or process
state. Schedule comparisons run serially.

Duck caches compiled test and dependency objects, `.dki` interfaces, and linked
test executables (via `.link.stamp`) under the test output directory, and reads
fresh `.dki` interfaces from the program's build directory when available.
Repeating a run or changing the filter reuses matching objects and skips
relinking when inputs and native libraries are unchanged. Editing a module
rebuilds its affected dependents. Pass `--opt-deps` with `--profile debug` to
compile dependency library objects at `-O2` (cached separately as
`<module>.O2.library.cache`) while keeping the tested module at `-O0`.

`--compare-schedules` evaluates scheduling with those same tests. Each module is
built with its tasks and with `--sequential`, and the tests run `--samples` times
(default 5) under the sequential baseline and at `DUCK_WORKERS` 2, 4, and the
default. Samples are interleaved with a rotating start, so slow drift during the
run does not favor one schedule. A schedule with any failing sample is discarded.
The others report the median, minimum, and maximum of the summed test time, and a
schedule counts as faster or slower only when its middle half does not overlap
the baseline's. A module whose code has no tasks is reported and skipped. The
command fails only when the sequential baseline itself fails.

Candidates only use less or more of the parallelism that dependency analysis
already accepted, so the result can reject or prefer a schedule but cannot make
a new one legal: a passing test says nothing about races it did not happen to hit.

The command exits with `0` when every module passed and `1` when any test failed
or crashed, or when filters matched no test in any module.

## Tests

`Tests/build_tool.py` invokes the C++ executable to verify graph validation,
source ownership, selection, direct dependency enforcement, separate object
builds, native linking, paths with spaces and shell metacharacters, recursive
globs, TOML validation, failed rebuilds, and exclusion of stale disabled objects.
CMake registers it when
Python is available. Python is used only by this test harness, not by the build
tool. Run the full suite with:

```powershell
ctest --test-dir build -C Debug --output-on-failure
```


## Library projects and project references

An executable can reference separately maintained library projects:

```toml
version = 1
references = ["../Quaxel-Engine/Quaxel.dkp"]
[project]
name = "Hellfeather"
entry = "game"
[modules.game]
sources = ["Source/**/*.dk"]
depends = ["quaxel_core"]
```

The referenced manifest owns its module definitions:

```toml
version = 1
[project]
name = "Quaxel"
kind = "library"
[modules.quaxel_core]
sources = ["Source/Core/**/*.dk"]
```

`project.kind` defaults to `executable`. Libraries must omit `entry` and compile
all enabled modules to objects without linking an executable. Every library
module is compiled with `--library`, so it cannot define Main. Executable
projects still require an entry module. References may only target libraries.

References resolve relative to their declaring manifest, recursively. Imported
sources and native link paths retain that manifest's base directory. Imported
modules retain their names; the root project's enabled/disabled overrides apply
to the combined module graph. Referenced toolchain/build-directory settings are
used only when building that library directly; the consuming root owns its build.
Root modules must explicitly depend on imported modules to call their functions.
Project reference cycles and duplicate module names are rejected (including a
shared library reached through multiple reference paths). This first version
requires a reference tree without shared dependencies. References do not provide
packages, version resolution, binary interfaces or a module namespace.
