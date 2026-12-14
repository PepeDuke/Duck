# duckq: search Duck code by writing Duck

`duckq` finds code in a Duck project by its shape. **A query is Duck with holes**:
you write the code you are looking for and leave out what doesn't matter.

- `_` stands for any one name, type or expression.
- `...` stands for any number of arguments, parameters or statements.
- `*` inside a name is a wildcard: `On*`, `*Item*`.

duckq parses every source file with the compiler's own front end, so `World.Spawn(x)`
and `Spawn ( x )` are the same call, a string never matches a name, and one
container written across several files shows up as all its parts. It doesn't
type-check, so it also works on code that doesn't compile yet.

```powershell
cmake --build build --config Release --target duckq
.\duckq.cmd "_ :: Item()"           # Windows
./duckq "_ :: Item()"               # Linux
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
| `--explain` | print how the query was read, including the syntax tree it matches, without searching |

`duckq list containers|functions|enums|statics|tests|modules|files` lists what the
project has.

`DUCKQ_TIMINGS=1` prints how long each loading phase took. Hellfeather (261 files
across six project variants) loads in about 0.4 s with a Release build.

The exit status is 0 when something was found, 1 when nothing was, and 2 on an
error, as with grep.

## Files that don't parse

A file that fails to parse gives a warning with its position. It is still searched
for names, strings and comments, and its containers are still found by name, but
code shapes, signatures and outlines can't see inside it.

## Limits

- Code is searched after preprocessing, so only the `#if` branch that the current
  `#define`s select is seen. A function written in both branches is found once.
  Name and string searches are affected the same way; comment searches read the
  raw text, so they see every branch.
- Parameter names in a signature query are ignored: `_ _(float deltaTime)` also
  finds `Intensity(float age)`.
- `_.Foo(...)` doesn't find a method called without a receiver inside its own
  container, since that looks the same as a call to a free function.

## How it works

- `Index.cpp` reads the project through `BuildTool/Project.h`, the same reader `duck`
  uses, with its glob cache on so variants that list the same folders walk them once.
  It lexes and preprocesses every file, collects container names and macros from all
  of them (and from `Standard/`), then parses each file on its own so one broken file
  doesn't hide the rest. Lexing and parsing run on several threads, as in duckc. It also finds each container fragment's lines
  from the tokens, and each file's comments from the raw text, since the lexer drops
  them.
- `Query.cpp` sorts a query by shape. A code shape is parsed as the body of a
  synthetic function; a declaration shape is parsed as a function or a field of a
  synthetic container. Holes become names the compiler never produces.
- `Search.cpp` matches the pattern's syntax tree against every statement and
  expression. Node kinds and operator tokens must be equal, names may hold
  wildcards, and holes match anything. A part the pattern leaves out matches
  anything too.
- `Output.cpp` prints `file:line:column: source line` results, code blocks, or JSON.

Tests: `Tests/query_tool.py`, run by CTest as `tools.query`, against
`Tests/QueryFixture` (`Game/Broken.dk` fails to parse on purpose).
