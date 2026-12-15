# duckq: search Duck code by writing Duck

`duckq` finds code in a Duck project by its shape. **A query is Duck with holes**:
you write the code you are looking for and leave out what doesn't matter.

- `_` stands for any one name, type or expression.
- `...` stands for any number of arguments, parameters or statements.
- `*` inside a name is a wildcard: `On*`, `*Item*`, `On*(...)`, `_.Max* = _`. It must
  touch the name; with spaces, `a * b` is a multiplication, and `Item* x` is a pointer.

duckq parses every source file with the compiler's own front end, so `World.Spawn(x)`
and `Spawn ( x )` are the same call, a string never matches a name, and one
container written across several files shows up as all its parts. It doesn't
type-check, so it also works on code that doesn't compile yet.

```powershell
cmake --build build --config Release --target duckq
.\duckq.cmd "_ :: Item()"           # Windows
./duckq "_ :: Item()"               # Linux
```

To call `duckq` from any folder, name a folder that is on PATH. Each Release build
then copies duckq there. A `duckq serve` that runs from there keeps running, but a
newer duckq doesn't use it: stop it and start it again.

```powershell
cmake -S . -B build -DDUCKQ_INSTALL_DIR="$HOME\.local\bin"
cmake --build build --config Release --target duckq
```

## What a query finds

The query's shape decides what it searches for, following Duck's own rule that a
name with `()` is a function and a name without is a container.

| Query | Finds |
|---|---|
| `Player` | all code of container Player, every fragment in every file, with its chained `#{ } @{ } ={ } T{ }` blocks and the comments above it |
| `Player #{` &nbsp; `Player T{` &nbsp; `Player {` | only those blocks of Player (also `@{` and `={`) |
| `Tier #@` | enum Tier |
| `Player.` | outline: fields, constructors, methods, properties, statics, tests, nested containers |
| `Spawn()` | declarations of Spawn, every overload, with their code |
| `Player.Update()` | one method; `Player()` gives Player's constructors |
| `int _(Item&, ...)` | functions with that signature; `_ Name(...)` for any result |
| `Item* _` | fields, statics and locals of that type |
| `Item* _ :: null` | owning ones only |
| `Spawn(...)` | calls of Spawn: written with arguments, a call is a use, not a declaration |
| `_.Spawn(...)` | method calls; `_..Tick(...)` duck calls; `?_.Tick(...)` guarded calls |
| `_ :: Item()` | owning allocations of an Item, including `Item* x()` |
| `_ :: _` | every ownership move, into a local or a field |
| `return ::_` | every function that hands ownership to its caller |
| `_.Rooms += _` | appends to a field named Rooms (`_.` also covers the implicit `this`) |
| `for _ : _.Rooms` | loops over Rooms; a loop or `if` written without a body matches any body |
| `P{ ... }` &nbsp; `${ ... }` | task starts, ordered blocks |
| `"hello"` | string literals containing hello |
| `// TODO` | comments containing TODO |
| `Spawn`, when no container is called that | every declaration and use of the name |
| `*Desync*` | the same for every name that fits, containers included, one line each |
| `Player in Game/Hud.dk` | Player's code if it is there, else every use of the name there |
| `_.Playing` | the same for a name after any receiver or none; `Cutscene.Playing` only where it is written that way |

Several statements, one per line, find that run of statements anywhere in a body.

### Several at once

`or` joins queries of any shape. A place that several find shows once, and a line on
standard error says how many each found, so a name that found nothing stands out:

```powershell
duckq "*Desync*" or "*Mirror*" or "Spawn(...)" in Net
# duckq: found *Desync* 13, *Mirror* 9, Spawn(...) 0
```

`or`, `in` and `not in` are words of their own, outside the quotes of a query. Files can
stand among the queries, see [below](#reading-what-was-found).

### Scope

`in <scope>` at the end searches only inside a module, a container (wildcards
allowed), a function written with `()`, a folder, a file or lines of one. Several
scopes may follow, and `not in` leaves some out. Paths may be full, or start from
the working folder:

```powershell
duckq "_ :: _" in Player.Update()
duckq "Spawn(...)" in game
duckq Spit in "*Landmark*"
duckq Spit in Source/World Net/Client
duckq "_.Row(...)" in Source not in Source/UI Tests
duckq "Spawn(...)" in Game/Player.dk:100-240
```

A file needs only as many of its folders as tell it apart: `in Player.dk`. When several
have that name, all of them are searched.

### Reading what was found

`-r` shows the code around every result, so that searching and reading take one step:

```powershell
duckq -r "*Desync*" or "*Mirror*" or "*Hold*" in Net/Client/HellfeatherNetClient.dk
```

Results are gathered by function, with `>` before the lines that match. Results
outside functions show the stretch of members or declarations they are in. An answer
has at most about 24,000 characters, which all results share. Each starts as a
heading, then gets its first matches, 12 lines above and 20 below each match, 20 above
and 40 below, and last its whole function, one step at a time for all of them while
there is room. So a few results show whole functions and hundreds shrink evenly, and
standard error says what is missing:

    duckq: 39 matches in 9 functions and 1 other place; 4 shown in part

With more than one place, all of them follow, by file, so an answer that was cut short
(by `| head`, say) still tells where the rest is. `60+3` means three more matching
lines, and the list stops after about 2,000 characters:

    duckq:   Game/Player.dk: 15 Player.Update; 40,52,60+3 Player.Draw

`-C <n>` sets the lines around each match instead, and `--full` removes the limit.

Code can also be read by its place:

| | |
|---|---|
| `duckq Game/Player.dk:316` | the whole function around line 316 |
| `duckq Game/Player.dk:660-1110` | those lines; `660,1110` and `660-` work too. Says which functions they cut through |
| `duckq Game/Player.dk` | an outline of the file |
| `duckq -r Game/Player.dk` | its code |

Several places may follow each other, and the name of a file is enough: `Player.dk`
means every file of the project called that. A line can only be in one, so
`Player.dk:316` lists them when there are more. This also works for files of other
projects, and for those of none, by their path.

`or` joins files and searches, so one command reads some files and finds where they are
used. `in` narrows only the searches:

```powershell
duckq -r Picture.dk Agent.dk or "*Picture*" in Frame.dk Swapchain.dk
```

Matches inside such a file are marked in it and not shown again. Every match gets its
line first, then the files their code, then the matches more around them. A file that
does not fit stops between two functions, and standard error says how to read on:

    duckq: Source/Engine/Agent.dk stops at line 319 of 378; read on with Source/Engine/Agent.dk:320-, which has
    duckq:   Source/Engine/Agent.dk: 320-327 QuaxelAgentLink.Reply; 329-335 QuaxelAgentLink.Refuse

### Pipes

Results go to standard output, one per line, and notes and errors to standard error,
so `head`, `grep`, `sort` and `Select-Object` work as usual. `in -` takes the scope
from a pipe and searches only there:

```powershell
duckq "Update()" | duckq "Spawn(...)" in -       # calls of Spawn made in any Update
git diff --name-only | duckq "_ :: _" in -       # ownership moves in the changed files
rg -l -g "*.dk" "boss" . | duckq "Spawn(...)" in -
```

- A declaration shown with its code (`Update()`, `Player`) covers all of that code. Any
  other result covers only its own line. After `-r`, the functions shown are searched
  whole, also the lines left out.
- Other programs' lines must start with `path.dk` (the whole file) or `path.dk:line`.
  Paths are read from the working folder, so run both commands in the same one.
- An empty pipe gives no results, never the whole project. `--json` can't be piped back in.
- Without the `in -`, duckq ignores what is piped in.

A query of just `-` is read from the pipe. It needs no quoting and can have several lines:

```powershell
'"hello"' | duckq -
'// TODO' | duckq - in game
```

### Quoting

The shell splits an unquoted query into words, and duckq joins them back with
spaces, so `duckq _ :: _ in Player` works as it is. Quote a query that has
characters the shell treats specially: `&`, `|`, `<`, `>`, `(` in PowerShell, `*`
and `?` in a Unix shell, and quotes.

## Options

| Option | |
|---|---|
| `-p <path>` | a `.dkp` project, a folder or a `.dk` file. Without it duckq uses the project files of the nearest folder, from the working folder upward, that has any. All of them are searched together (`Game.dkp`, `Game.Web.dkp`, `Game.Server.dkp`, …), for every system their `{system}` patterns can name, so platform-only files are found too. With no project file it searches every `.dk` under the working folder. |
| `--refs` | also search the modules of referenced library projects. They are always read, so their containers and macros parse correctly either way. |
| `--json` | results as JSON: `kind`, `name`, `module`, `file`, `line`, `column`, `endLine`, `text`, plus `firstLine` and `code` for results that show code, and `condition` (with `"compiled": false` when it is off) for code under an `#if` that may not be compiled |
| `-c`, `--count` | only the number of results |
| `-C <n>` | n lines of context around each one-line result, as `grep -C` does |
| `-r`, `--read` | the code around each result, as much as fits in one answer |
| `--full` | leave nothing out of `-r`, and don't cut lines over 240 characters around the match |
| `-i` | ignore case in names, strings and comments |
| `--explain` | print how the query was read, without searching: the syntax tree it matches, and what a file must contain to be looked into |
| `--no-cache` | neither read nor write the index, and don't ask a server |

`duckq list containers|functions|enums|statics|tests|modules|files` lists what the
project has.

The exit status is 0 when something was found, 1 when nothing was, and 2 on an
error, as with grep.

When a query finds nothing, notes on standard error say what comes close: names that
contain it, the same text in strings and comments, or places outside the scope.

## Speed: the index and the server

There is nothing to set up. The first query reads the project, and while its answer
prints, a second thread writes what it learned to `.duck/index/` beside the project
file. Later queries read only files that changed, and parse only files that could
match. `duck build` leaves the same facts beside each module's object, so the first
query after a build has little to read. Deleting `.duck/index` is always safe.

For many queries in a row, `duckq serve` keeps the project in memory. Every other
`duckq` about that project then asks it, with the same output:

```powershell
duckq serve              # in its own terminal; -p <path> for another project
duckq serve --stop
```

It checks every file's time on each request, so edits show at once. It stops by
itself after half an hour without a query, and only answers the user who started it.
On Windows a running server also keeps `duckq.exe` from being rebuilt.

Median of 14 queries on Hellfeather, in milliseconds, whole process:

| | main (115 files) | multiplayer (251 files) |
|---|---|---|
| before the index | 255 | 474 |
| `--no-cache` | 81 | 182 |
| with the index | 21 | 26 |
| with a server | 12 | 18 |

`DUCKQ_TIMINGS=1` prints how long each phase took, and how many files were lexed and
parsed.

## Code under `#if`

The code of every `#if` and `#else` is searched, whatever the flags are. A result that
this project does not compile says so:

    Source/Show/Dev/AgentState.dk:82:39: out.String("person", Talk.Speaker)  (#if MCP, off)

Without `off`, duckq can't tell: the projects that list the file give the flag different
values, or no project gives it one. Flags are as a debug build has them, and code that
is on has no mark. A flag's own name finds the places that test it: `duckq MCP`.

## Files that don't parse

A file that fails to parse gives a warning with its position, when the query could
have matched something in it; `duckq list files` marks them all. Such a file is still searched
for names, strings and comments, and its containers are still found by name, but
code shapes, signatures and outlines can't see inside it.

## Limits

- A macro defined differently in two `#if` branches is expanded as the active one says,
  also in the other branch.
- Test assertions (`T.IsTrue(...)`) can't be queried as code: the compiler replaces
  them while it parses. Search for the text around them or use `Name T{`.
- Parameter names in a signature query are ignored: `_ _(float deltaTime)` also
  finds `Intensity(float age)`.
- `_.Foo(...)` doesn't show a method called without a receiver inside its own
  container, since that looks the same as a call to a free function. A note says how
  many such places there are; `Foo(...)` finds both.

## How it works

- `Plan.cpp` finds the files through `BuildTool/Project.h`, the same reader `duck`
  uses, for every variant and system. It remembers the time of each project file and
  searched folder, and the list holds until one of them changes.
- `Facts.cpp` describes what is kept about a file: every name in it (as sorted
  hashes), its container fragments, declarations, strings and comments, and which
  kinds of statements and expressions it has. Facts are flat records, the same in
  memory and on disk. How a file parses also depends on the containers and macros of
  other files, so its facts carry a hash of those it mentions and are dropped when
  that changes.
- `Store.cpp` reads and writes index files (`.dkqi`): one per project, replaced in
  one step, checked by hash. `FrontendId.cmake` hashes the sources of the lexer, the
  parser and the facts into them, so a changed compiler ignores old ones.
- `Index.cpp` brings the facts up to date and loads text, tokens or syntax trees of
  the files a query asks for. Reading, lexing and parsing is `duck::Frontend`, the
  loader duckc itself uses. For duckq it also gives every file with an `#if` again with
  other branches taken, until all were. Each version parses by itself, so a function in
  both branches never clashes, and their facts are merged. duckc compiles only one, so
  its builds leave such files out of the facts they write.
- `Query.cpp` sorts a query by shape. A code shape is parsed as the body of a
  synthetic function; a declaration shape is parsed as a function or a field of a
  synthetic container. Holes become names the compiler never produces. It also
  lists the names and kinds a file must have to match, which is checked on the facts
  before the file is parsed. `--every-file` skips that check, to test it.
- `Search.cpp` matches the pattern's syntax tree against every statement and
  expression. Node kinds and operator tokens must be equal, names may hold
  wildcards, and holes match anything. A part the pattern leaves out matches
  anything too.
- `Request.cpp` splits the words of a command into queries, scopes and places, and
  `Places.cpp` finds the code at a place. `Hints.cpp` says what comes close to a query
  that found nothing.
- `Read.cpp` gathers results by function for `-r` and shares out the room. A file is
  made of functions and the stretches between them, so every line belongs to one.
  Files asked for with `-r` take their room from the same budget.
- `Output.cpp` prints `file:line:column: source line` results, code blocks, or JSON.
- `Command.cpp` runs one command; `Server.cpp` runs them for other processes, over a
  named pipe on Windows and a Unix socket elsewhere.

Tests: `Tests/query_tool.py`, run by CTest as `tools.query`, against
copies of `Tests/QueryFixture` (`Game/Broken.dk` fails to parse on purpose). Every
query runs with the index, without it and through a server.
