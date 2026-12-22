# duckq — search, edit and check Duck code

[Edit files and functions](#edit-files-and-functions) · [Search by shape](#what-a-query-finds) · [Ask the compiler](#ask-the-compiler)

`duckq` finds code in a Duck project by its shape. **A query is Duck with holes**:
you write the code you are looking for and leave out what doesn't matter.

- `_` stands for any one name, type or expression.
- `...` stands for any number of arguments, parameters or statements.
- `*` inside a name is a wildcard: `On*`, `*Item*`, `On*(...)`, `_.Max* = _`. It must
  touch the name; with spaces, `a * b` is a multiplication, and `Item* x` is a pointer.

duckq parses every source file with the compiler's own front end, so `World.Spawn(x)`
and `Spawn ( x )` are the same call, a string never matches a name, and one
container written across several files shows up as all its parts. A query needs no
types, so it also works on code that doesn't compile yet.

It also knows what the compiler knows: every error, without building, and what each
name refers to. See [Ask the compiler](#ask-the-compiler).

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

## Edit files and functions

Start with the same function name or file location you use to read code.
Preview a change with `--dry-run`, then repeat it without that option to save.

```powershell
duckq -r -F 'Speed +=' in Player.dk
duckq replace --dry-run 'Player.Update()' 'Speed += deltaTime' 'Speed -= deltaTime'
duckq replace 'Player.Update()' 'Speed += deltaTime' 'Speed -= deltaTime'
duckq check
```

`-F` searches for literal text anywhere on a line, including comments and broken
code. It returns one result per matching line. Combine it with `-i`, `-r`, `-C`,
`-c`, `--json`, `or`, `in` and `not in` as usual.

| Command | Effect |
|---|---|
| `duckq write New.dk 'Main() {}'` | Create a file in an existing folder. Overwriting requires `write --force`. |
| `duckq write Player.dk:8-10 '    float Speed = 3.0'` | Replace lines 8 through 10 with one line. |
| `duckq write 'Player.Update()' ...` | Replace the declaration and body, including the signature. |
| `duckq after Player.dk:8 '    int Lives = 3'` | Insert a line after line 8. |
| `duckq before 'Player.Update()' '    // Once per frame'` | Insert before the declaration and the comment right above it. |
| `duckq append Game/Player.dk '// TODO'` | Add lines to an existing file. |
| `duckq replace --all Player.dk 'Speed' 'Rate'` | Replace every occurrence, including parts of names, comments and strings. |

Pipe multiline code as the last argument. To insert a test in a file that
cannot yet parse, select a unique line by a literal substring.

```powershell
@'
    StartsAtRest()
    {
        Player p(0)
        T.AreEqual(p.Speed, 0.0)
    }

'@ | duckq before --match 'StartsWithOneRoom()' Player.dk
```

- Options go **before the target**. Supply indentation as it should appear.
  Omit the final argument or use `-` for UTF-8 input. Empty pipes fail.
  For `replace`, one final line ending from a pipe is stripped. Pass an
  empty argument to remove the matched text.
- Text that is not **UTF-8** is refused, with its line, and nothing is written.
  For piped text, `--encoding utf16` or `--encoding windows-1252` before the target
  converts it to UTF-8, and `--encoding raw` saves the bytes as they are. duckc
  reads only UTF-8. Windows PowerShell 5.1 pipes `é` or `—` as `?`, which no
  program can notice: run `$OutputEncoding = [Text.UTF8Encoding]::new($false)`
  first, or pass the text as an argument.
- Edits use **whole lines** for targets. `:8` selects line 8 alone and
  `:8-` selects through the end. Use a unique function or method with
  `()`, or specify lines for overloads and declarations sharing a line. When a
  name or text is in several places, the message lists them with their lines.
- A function doesn't include the comment above it: `write` keeps that comment and
  says so, and `before` inserts above it. `before --match` inserts right above the line.
  Use `-p Game.dkp` before the target when the parser needs a particular project.
- Whole-file `write` and `append` use the given path. Other edits also resolve
  unique Duck file suffixes. Explicit paths work for other UTF-8 files,
  including `.dkp` manifests. Use line numbers only with `.dk` files.
- Each command edits one file locally, even with a server running.
  `replace` expects exactly one case-sensitive literal match by default.
  `--all` stays within the target. Edits preserve an existing UTF-8 BOM
  and use the line endings around the change, also in files that mix them. A completed temporary file is published
  after rechecking the original. Creation requires hard link support.
- A successful edit or preview exits with 0. Invalid targets, ambiguous
  matches and write failures exit with 2. Run `duckq check` separately.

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
| `Spawn(Item&, int)` | the same for any result, when the parameters are types; with values it finds calls |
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

## Ask the compiler

A query sees code as it is written: `_.Update(...)` finds the calls of every `Update`.
These questions are answered by the compiler's own analysis instead, so they tell one
`Update` from another. Nothing is built, and no code is made.

| | |
|---|---|
| `duckq check` | every error a build would report, for all projects here |
| `duckq uses Player.Health` | every use of it, and how it is used |
| `duckq uses Player.Health as write` | only some ways of using it |
| `duckq callers Spawn()` | the functions that call it |
| `duckq calls Player.Update` | what it calls |
| `duckq what Player.Update` | its type, comment, module, overrides and number of uses |
| `duckq members Player` | fields, properties and methods, also inherited ones |

`in` and `not in` narrow them, `or` joins several names (`uses Player.Health or
Player.Mana`), and `-r`, `-c`, `-C`, `--json`, `--refs` and pipes work as for queries.

    > duckq uses Unit.Health in Game
    Core/Unit.dk:9: field Unit.Health  int
      Game/Boss.dk:9:9: write  Health = health  (in Boss.Boss)
      Game/Boss.dk:15:19: read  Phases += Health  (in Boss.Update)

### Names

A name is written with as many of its parts as tell it apart: `Health` is every
`Health`, each under its own heading, and `Player.Health` one. When something has
exactly that name, only it is meant, and a note counts the rest. `()` asks for a
function, so `Player` is the container and `Player()` its constructors. A name can have
wildcards.

A member can be named through a container that only inherits it: `Boss.Health` is
`Unit.Health` when Boss gets it from there, and a note says so. With several parents it
is the one the compiler takes: each parent left to right, with all it inherits.

A place names anything, also locals and parameters, which have no name of their own:
`duckq uses Game/Player.dk:88:14` is about the name at line 88, column 14. The column
can be left out when the line declares something or has only one name.

### Ways of use

| | |
|---|---|
| `call`, `construct`, `value` | called; built, as in `Item(1)`; a function used without calling it |
| `read`, `write`, `move`, `alias`, `reference` | `x += 1` is both a read and a write; `reference` is passed by `&` or the object a method is called on |
| `type` | written as a type, together with where: `field`, `parameter`, `result`, `local`, `cast` |
| `parent`, `override`, `attribute`, `markup`, `using` | |
| `path` | a container named on the way to something in it, as `World` in `World.Spawn()` |
| `declaration` | another block of a container, or accessor of a property; only shown when asked for |

### Certain, and maybe

What is listed under a declaration is certain. Everything else that the name could
mean follows under `maybe` with the reason, and is never mixed in:

    maybe, in a function with errors:
      Game/Main.dk:48:16: Print(next.Health)  (in Main)

- A function with errors is known up to the first one. A file that doesn't parse, and a
  module with errors in its declarations, are not known at all, nor are the modules that
  use that one. There the name is searched for, as a query would.
- The summary says whether the answer is all there is:

      Update(): 180 calls in 18 files; complete here, as all 193 places that say Update are accounted for

  duckq compares what the compiler knows with every place in the searched code where the
  name is written. It says this only when nothing is left over and no function or module
  has errors. "Here" is the projects and the scope that were searched: an engine does not
  know the games that use it. With `--exact` or a `*` in the name it didn't look, and says so.
- When several files declare the name, it also lists which files only call one, have their
  own and call one, or only have their own, with the number of calls in each.
- Code that `#if` leaves out of every build is searched the same way. It has a heading
  and a count of its own, with the flags that leave it out:

      PrepareSim: 72 calls, and 1 not compiled, in #if ROYALE_SOAK (ROYALE_SOAK = false)

  Its places are found by name, so one may belong to something else of that name.
  `callers` takes only those written as a call. Code that some builds do compile is
  certain, and the count says so: `2 of them only in some builds, in #if MCP`.
  `calls` doesn't list what a function calls in such code, but names the lines.
  With `--json` these places have `condition`, and `"compiled": false` when no build has them.
- A call of a method may run one that overrides it, and `x..Update()` any method of that
  name. `callers` lists both for the override.
- When nothing that was checked declares the name, it says so and shows where the name
  is written.

Standard error says how many of each there are, and what has errors. `--exact` leaves
every maybe out, and `--json` has `certain` and `reason` for each.

A use that only some of the projects compile says which: `(only in Game.Web.dkp)`.

### What is checked

Every module of every project here, with tests and debug flags, as `duck build` would
compile it: for this system, and for wasm64 when the project has `[web]` settings.
`--target windows`, `linux` or `wasm64` checks all projects for that one instead. Files
that no module lists are not checked, and a folder without a `.dkp` has nothing to check.

`check` can't report what only linking finds, nor a task that starts in a wasm64 build,
which is refused while code is made.

## Options

| Option | |
|---|---|
| `-p <path>` | a `.dkp` project, a folder or a `.dk` file. Without it duckq uses the project files of the nearest folder, from the working folder upward, that has any. All of them are searched together (`Game.dkp`, `Game.Web.dkp`, `Game.Server.dkp`, …), for every system their `{system}` patterns can name, so platform-only files are found too. With no project file there, duckq refuses and writes nothing, unless a file or folder in the command belongs to a project (`in Hellfeather/Source`). Name a folder here to search every `.dk` under it without a project. |
| `--refs` | also search the modules of referenced library projects. They are always read, so their containers and macros parse correctly either way. |
| `--json` | results as JSON: `kind`, `name`, `module`, `file`, `line`, `column`, `endLine`, `text`, plus `firstLine` and `code` for results that show code, and `condition` (with `"compiled": false` when it is off) for code under an `#if` that may not be compiled |
| `-c`, `--count` | only the number of results |
| `-C <n>` | n lines of context around each one-line result, as `grep -C` does |
| `-r`, `--read` | the code around each result, as much as fits in one answer |
| `--full` | leave nothing out of `-r`, and don't cut lines over 240 characters around the match |
| `-i` | ignore case in names, strings and comments |
| `--exact` | leave out what `uses`, `callers` and `calls` are not certain of |
| `--target <system>` | what to check for: `native`, `windows`, `linux` or `wasm64` |
| `--explain` | print how the query was read, without searching: the syntax tree it matches, and what a file must contain to be looked into |
| `--no-cache` | neither read nor write the index, and don't ask a server |

`duckq list containers|functions|enums|statics|tests|modules|files` lists what the
project has.

The exit status is 0 when something was found, 1 when nothing was, and 2 on an
error, as with grep. `check` gives 0 without errors in the code, and 1 with some.

A project file that cannot be read, such as one with a typo or a missing `include`, is
named on standard error with the reason. The other projects are still searched or
checked, but the exit status is 2, because the answer lacks that project's code.
An edit that worked still gives 0.

`duckq list links` writes out everything the compiler linked, a tab between the columns,
for scripts: the build, file, line and column, then for a declaration `symbol` with its
kind, name, key and type, and for a use its ways, the kind, name and line of what it
refers to, and the declaration it is in.

When a query finds nothing, notes on standard error say what comes close: names that
contain it, the same text in strings and comments, or places outside the scope.

## Speed: the index and the server

There is nothing to set up. The first query reads the project, and while its answer
prints, a second thread writes what it learned to `.duck/index/` beside the project
file. Later queries read only files that changed, and parse only files that could
match. Saving a file doesn't make it read the project files again; adding, removing or
renaming one does. Edits by name use the same index. `duck build` leaves the same facts beside each module's object, so the first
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

The first question for the compiler checks every module, side by side, and keeps the
result of each in `.duck/index/` too (50 MB for Hellfeather's 40 module builds). After
an edit, only modules that can notice it are checked again: those with the file, and
those that use one whose declarations changed. In such a module, when its declarations
still mean the same, only the functions of the edited files are. Changing code inside
functions, comments or line breaks is such an edit; adding or changing a function, a
field or a macro is not, and then every function in the module is checked.

Times on Hellfeather, whole process:

| | `-p Hellfeather.dkp` | all 6 projects (40 module builds) |
|---|---|---|
| the first question, with no index | 1.3 s | 3.6 s |
| after an edit inside a function | 0.4 s | 0.8 s |
| after a changed declaration in its main module | 0.9 s | 2.8 s |
| nothing changed | | 30 to 50 ms, 20 to 35 ms with a server |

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
- `Model.cpp` checks modules with `duck::checkModule`, the part of duckc that finds
  mistakes. Each module's interface is made from its sources as they are and given to
  those that use it, never taken from a build. A result is kept under a key of
  everything it was made from, so projects that build a module alike share one, in a
  `.dkqc` file for each build.
  A file whose functions had no errors is settled: while the file and the module's
  surroundings (a hash of what the module and those it uses declare) stay the same, its
  links are taken over instead of analyzed again. A module with a `P{ }`, a `#Call()` or
  file statements is always checked whole, since errors there depend on other functions.
- `Links.cpp` walks a checked module's syntax tree and reads off what the compiler found
  each name to be. `DUCKQ_LINK_KINDS` is the table of the ways of use: `as`, results and
  error messages all come from it. Links are flat records like facts.
  A question reads few of them: lists sorted by name, by place, and by which symbol a
  link is from or to lead straight to the right ones, and only the 16 KB pages they are
  on are read from the file. Each page has a hash of its own. When one turns out to be
  damaged, the files are read whole, what is damaged is checked again, and the answer is
  made anew. Only a name with a wildcard is compared with all of them. A server reads the
  files whole and then closes them.
- `Relations.cpp` answers the questions. The same thing seen from several modules has
  the same kind and key, and is declared in the same file. Where it is comes only from
  the module that declares it: the others may have been checked before lines moved.
- `Check.cpp` prints errors, each once for all builds.
- `Output.cpp` prints `file:line:column: source line` results, code blocks, or JSON.
- `Command.cpp` runs one command; `Server.cpp` runs them for other processes, over a
  named pipe on Windows and a Unix socket elsewhere.

Tests: `Tests/query_tool.py`, run by CTest as `tools.query`, against
copies of `Tests/QueryFixture` (`Game/Broken.dk` fails to parse on purpose) and
`Tests/QueryLinks`, for the questions about links. Every query runs with the index,
without it and through a server.
