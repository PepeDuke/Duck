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

### Scope

`in <scope>` at the end searches only inside a module, a container (wildcards
allowed), a function written with `()`, or a folder or file:

```powershell
duckq "_ :: _" in Player.Update()
duckq "Spawn(...)" in game
duckq Spit in "*Landmark*"
duckq Spit in Source/World
```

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
  other result covers only its own line.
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
| `--json` | results as JSON: `kind`, `name`, `module`, `file`, `line`, `column`, `endLine`, `text`, plus `firstLine` and `code` for results that show code |
| `-c`, `--count` | only the number of results |
| `-C <n>` | n lines of context around each one-line result, as `grep -C` does |
| `-i` | ignore case in names, strings and comments |
| `--explain` | print how the query was read, without searching: the syntax tree it matches, and what a file must contain to be looked into |
| `--no-cache` | neither read nor write the index, and don't ask a server |

`duckq list containers|functions|enums|statics|tests|modules|files` lists what the
project has.

The exit status is 0 when something was found, 1 when nothing was, and 2 on an
error, as with grep.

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

## Files that don't parse

A file that fails to parse gives a warning with its position, when the query could
have matched something in it; `duckq list files` marks them all. Such a file is still searched
for names, strings and comments, and its containers are still found by name, but
code shapes, signatures and outlines can't see inside it.

## Limits

- Code is searched after preprocessing, so only the `#if` branch that the current
  `#define`s select is seen. A function written in both branches is found once.
  Name and string searches are affected the same way; comment searches read the
  raw text, so they see every branch.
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
  loader duckc itself uses.
- `Query.cpp` sorts a query by shape. A code shape is parsed as the body of a
  synthetic function; a declaration shape is parsed as a function or a field of a
  synthetic container. Holes become names the compiler never produces. It also
  lists the names and kinds a file must have to match, which is checked on the facts
  before the file is parsed. `--every-file` skips that check, to test it.
- `Search.cpp` matches the pattern's syntax tree against every statement and
  expression. Node kinds and operator tokens must be equal, names may hold
  wildcards, and holes match anything. A part the pattern leaves out matches
  anything too.
- `Output.cpp` prints `file:line:column: source line` results, code blocks, or JSON.
- `Command.cpp` runs one command; `Server.cpp` runs them for other processes, over a
  named pipe on Windows and a Unix socket elsewhere.

Tests: `Tests/query_tool.py`, run by CTest as `tools.query`, against
copies of `Tests/QueryFixture` (`Game/Broken.dk` fails to parse on purpose). Every
query runs with the index, without it and through a server.
