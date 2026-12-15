"""duckq: every query shape against the QueryFixture project, without an index,
with one, and through a server; and what keeps the index and server up to date."""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

# Tests/json.py would shadow the standard json module.
sys.path = [p for p in sys.path if Path(p or ".").resolve() != Path(__file__).resolve().parent]
import json  # noqa: E402

parser = argparse.ArgumentParser()
parser.add_argument("--query", required=True)
options, rest = parser.parse_known_args()
options.query = str(Path(options.query).resolve())

# Copied, so that indexes and edits stay out of the repository.
SOURCE = Path(__file__).resolve().parent / "QueryFixture"
TEMP = tempfile.TemporaryDirectory(prefix="duckq-test-")


def copy_fixture(name):
    folder = Path(TEMP.name).resolve() / name
    shutil.copytree(SOURCE, folder, ignore=shutil.ignore_patterns(".duck"))
    return folder


FIXTURE = copy_fixture("shapes")
MODE = []  # Options every query of a test class gets.
ITEM, PLAYER, MORE = "Core/Item.dk", "Game/Player.dk", "Game/PlayerMore.dk"


def duckq(*args, folder=None, timings=False, piped=None):
    env = {**os.environ, "DUCKQ_TIMINGS": "1"} if timings else os.environ
    return subprocess.run([options.query, *MODE, *args], cwd=folder or FIXTURE, capture_output=True, text=True,
                          encoding="utf-8", timeout=60, env=env, **({"input": piped} if piped is not None else {}))


def index_files(folder):
    return list((folder / ".duck" / "index").glob("*.dkqi"))


class Server:
    """A duckq serve for a folder, stopped at the end of a with block."""

    def __init__(self, folder):
        self.folder = folder

    def __enter__(self):
        self.process = subprocess.Popen([options.query, "serve"], cwd=self.folder, stdout=subprocess.PIPE, text=True)
        assert "serving" in self.process.stdout.readline()
        return self

    def stop(self):
        return subprocess.run([options.query, "serve", "--stop"], cwd=self.folder, capture_output=True, timeout=60).returncode

    def __exit__(self, *_):
        if self.process.poll() is None:
            self.stop()
        try:
            self.process.wait(20)
        except subprocess.TimeoutExpired:
            self.process.kill()
            raise
        finally:
            self.process.stdout.close()


def found(*args):
    """The (file, line) of each result, from --json."""
    result = duckq("--json", *args)
    if result.returncode not in (0, 1):
        raise AssertionError(result.stderr)
    return [(hit["file"], hit["line"]) for hit in json.loads(result.stdout)]


class Shapes(unittest.TestCase):
    """Runs with an index, which the first query writes."""

    def check(self, query, *expected):
        args = query if isinstance(query, list) else [query]
        self.assertEqual(found(*args), list(expected), query)

    def test_container_merges_fragments(self):
        hits = json.loads(duckq("--json", "Player").stdout)
        self.assertEqual([(h["file"], h["line"]) for h in hits], [(PLAYER, 3), (MORE, 1)])
        first = hits[0]["code"]
        self.assertTrue(first.startswith("// The one the user steers."))  # Leading comments come along.
        self.assertIn("#{", first)
        self.assertIn("T{", first)

    def test_blocks_and_enums(self):
        self.check("Player T{", (PLAYER, 26))
        self.check("Player #{", (PLAYER, 23))
        self.check("Tier #@", (MORE, 16))

    def test_outline(self):
        hits = json.loads(duckq("--json", "Player.").stdout)
        kinds = {(h["kind"], h["name"]) for h in hits}
        self.assertIn(("field", "Player.Hand"), kinds)
        self.assertIn(("constructor", "Player.Player"), kinds)
        self.assertIn(("method", "Player.Total"), kinds)  # From the second file.
        self.assertIn(("static", "Player.Count"), kinds)
        self.assertIn(("test", "Player.StartsWithOneRoom"), kinds)

    def test_function_declarations_and_calls(self):
        self.check("Spawn()", (ITEM, 17), (ITEM, 25))
        self.check("Spawn(...)", (ITEM, 27), (MORE, 5), (MORE, 24))
        self.check("_.Spawn(...)", (MORE, 5), (MORE, 24))
        self.check("?_.Get(...)", (PLAYER, 18))
        self.check("_..Update(...)", (MORE, 30))

    def test_signatures(self):
        self.check("int _(Item&, ...)", (MORE, 10))
        self.check("_ Total(_, Item&)", (MORE, 10))
        self.check("Player _(...)", (PLAYER, 29), (MORE, 23))  # Also locals built with arguments.

    def test_fields_and_locals(self):
        self.check("Item* _", (ITEM, 19), (PLAYER, 5), (PLAYER, 6))
        self.check("Item* _ :: null", (PLAYER, 5))

    def test_ownership(self):
        self.check("_ :: Item()", (ITEM, 19), (MORE, 28))
        self.check("_ : Item()")  # A copy is not an owning allocation.
        self.check("_ :: _", (ITEM, 19), (MORE, 5), (MORE, 24), (MORE, 28))
        self.check("return ::_", (ITEM, 22), (ITEM, 27))

    def test_statements(self):
        self.check("_.Rooms += _", (PLAYER, 12), (MORE, 6))  # Implicit `this` counts as a receiver.
        self.check("for _ : _.Rooms", (PLAYER, 19))
        self.check("P{ ... }", (MORE, 27))

    def test_text_comments_and_names_stay_apart(self):
        self.check('"Spawn"', (ITEM, 5), (MORE, 27))
        self.check("// TODO", (MORE, 7))
        self.check("Spawn", (ITEM, 17), (ITEM, 25), (ITEM, 27), (MORE, 5), (MORE, 24))

    def test_scopes(self):
        self.check(["_ :: _", "in", "Player.Pick()"], (MORE, 5))
        self.check(["Spawn(...)", "in", "core"], (ITEM, 27))
        self.check(["Spawn(...)", "in", "Game/"], (MORE, 5), (MORE, 24))  # A folder.
        self.check(["Spawn(...)", "in", "Core/Item.dk"], (ITEM, 27))  # A file.
        self.check(["Rooms", "in", "Play*"], (PLAYER, 7), (PLAYER, 12), (PLAYER, 19), (PLAYER, 30), (MORE, 6))
        # An unquoted query: the shell's words are joined back together.
        self.check(["_", "::", "_", "in", "Player"], (MORE, 5))

    def test_broken_file(self):
        result = duckq("_ :: _")
        self.assertEqual(result.returncode, 0)
        self.assertIn("Game/Broken.dk:4:1: does not parse", result.stderr)
        self.check("Broken", ("Game/Broken.dk", 1))  # Still found by name.

    def test_output_modes(self):
        self.assertEqual(duckq("-c", "_ :: _").stdout.strip(), "4")
        self.assertIn("kind: code", duckq("--explain", "_ :: _").stdout)
        context = duckq("-C", "1", "?_.Get(...)").stdout
        self.assertIn("Game/Player.dk-17-", context)
        self.assertIn("Game/Player.dk:18:9:", context)
        self.assertIn("Main()", duckq("list", "functions").stdout)
        self.assertEqual(duckq("Nothing.Like.This()").returncode, 1)
        self.assertEqual(duckq("_ :: (").returncode, 2)

    def test_wildcards_in_code(self):
        spawns = [("Core/Item.dk", 27), (MORE, 5), (MORE, 24)]
        self.check("Sp*(...)", *spawns)
        self.check("*awn(...)", *spawns)
        self.check("S*wn(...)", *spawns)
        self.check("World.Sp*(...)", *spawns[1:])
        self.check("Wor*.Spawn(...)", *spawns[1:])
        self.check("_.Room* += _", (PLAYER, 12), (MORE, 6))
        self.check("_.*ooms += _", (PLAYER, 12), (MORE, 6))
        self.check("_ Pi*(...)", (MORE, 3))
        self.check("Play*(...)", (PLAYER, 29), (MORE, 23))  # Constructors, which the parser tells from calls.
        # Still a pointer, and still a multiplication.
        self.check("Item* _ :: null", (PLAYER, 5))
        self.assertIn("binary '*'", duckq("--explain", "Speed * _").stdout)
        self.assertIn("binary '*'", duckq("--explain", "_ = Speed*2").stdout)
        self.assertIn("parameters: Item* int", duckq("--explain", "_ _(Item*, int)").stdout)

    def test_names_are_not_hidden_by_a_container(self):
        # Item is a container in Core/Item.dk: elsewhere its uses show.
        uses = found("Item", "in", MORE)
        self.assertEqual(uses, [(MORE, 3), (MORE, 10), (MORE, 10), (MORE, 28)])
        self.assertEqual(found("It*m", "in", MORE), uses)
        self.assertTrue(json.loads(duckq("--json", "Item", "in", ITEM).stdout)[0].get("code"))  # Its code, where it is.
        # A wildcard lists every place such a name is written, containers too.
        hits = json.loads(duckq("--json", "It*m").stdout)
        self.assertIn(("container", ITEM), [(h["kind"], h["file"]) for h in hits])
        self.assertIn(("use", MORE), [(h["kind"], h["file"]) for h in hits])
        self.assertFalse([h for h in hits if "code" in h])
        self.assertLessEqual(set(found("It*m")), set(found("-i", "iT*M")))
        self.assertIn((MORE, 24), found("-i", "iT*M"))  # The local `item` too.
        self.assertEqual(found("-i", "rooms"), found("Rooms"))
        # Its own name, not the names of its members.
        self.assertNotIn("Player.Hand", [h.get("name") for h in json.loads(duckq("--json", "Pla*er").stdout)])

    def test_any_receiver(self):
        self.check("_.Rooms", (PLAYER, 7), (PLAYER, 12), (PLAYER, 19), (PLAYER, 30), (MORE, 6))
        self.check("_.Update()", (PLAYER, 15))
        self.check("_ _.Update(float)", (PLAYER, 15))
        self.check("_ T{", (PLAYER, 26))

    def test_note_on_calls_without_a_receiver(self):
        result = duckq("_.Spawn(...)")
        self.assertEqual(len(result.stdout.splitlines()), 2)
        self.assertIn("note: 1 more place matches without a receiver", result.stderr)
        alone = duckq("_.Spawn(1)")  # Only `::Spawn(1)` has that argument.
        self.assertEqual((alone.returncode, alone.stdout), (1, ""))
        self.assertIn("note: 1 place matches without a receiver", alone.stderr)
        self.assertNotIn("without a receiver", duckq("_.Spawn(1)", "in", "Player").stderr)
        self.assertNotIn("without a receiver", duckq("Spawn(...)").stderr)
        self.assertNotIn("without a receiver", duckq("_.Get(...)").stderr)

    def lines(self, piped, *args):
        result = duckq("--json", *args, piped=piped)
        self.assertIn(result.returncode, (0, 1), result.stderr)
        return [(hit["file"], hit["line"]) for hit in json.loads(result.stdout)]

    def test_piped_scope(self):
        everywhere = [(ITEM, 27), (MORE, 5), (MORE, 24)]
        # A declaration printed with its code covers that code.
        picks = duckq("Pick()").stdout
        self.assertEqual(self.lines(picks, "Spawn(...)", "in", "-"), [(MORE, 5)])
        self.assertEqual(self.lines(duckq("Player").stdout, "Spawn(...)", "in", "-"), [(MORE, 5)])
        # Any other line covers itself, also with context around it.
        calls = duckq("Spawn(...)").stdout
        self.assertEqual(self.lines(calls, "_ :: _", "in", "-"), [(MORE, 5), (MORE, 24)])
        self.assertEqual(self.lines(duckq("-C", "2", "Spawn(...)").stdout, "_ :: _", "in", "-"), [(MORE, 5), (MORE, 24)])
        # Three in a row.
        again = duckq("Spawn(...)", "in", "-", piped=picks).stdout
        self.assertEqual(self.lines(again, "Hand :: _", "in", "-"), [(MORE, 5)])
        # What other programs write: paths, path:line:text, ./, backslashes, full paths, CRLF.
        self.assertEqual(self.lines(f"README.md\n{MORE}\n", "Spawn(...)", "in", "-"), everywhere[1:])
        self.assertEqual(self.lines(f"./{MORE}:24:    item :: World.Spawn(5)\r\n", "Spawn(...)", "in", "-"), [(MORE, 24)])
        self.assertEqual(self.lines(f"{(FIXTURE / MORE).as_posix()}:5:9: error: x\n", "Spawn(...)", "in", "-"), [(MORE, 5)])
        if os.name == "nt":
            self.assertEqual(self.lines(".\\" + MORE.replace("/", "\\") + ":5:x\n", "Spawn(...)", "in", "-"), [(MORE, 5)])
        self.assertEqual(self.lines(f"{MORE}:5\n{ITEM}\n{MORE}:24\n{MORE}:5\n", "Spawn(...)", "in", "-"), everywhere)

    def test_piped_scope_problems(self):
        nothing = duckq("Spawn(...)", "in", "-", piped="")
        self.assertEqual((nothing.returncode, nothing.stdout), (1, ""))  # Never the whole project.
        self.assertIn("nothing was piped in", nothing.stderr)
        for piped, problem in ((duckq("--json", "Spawn(...)").stdout, "--json"), ("3\n", "names no .dk files"),
                               ("Else/Where.dk:3: x\n", "none of the piped .dk files")):
            result = duckq("Spawn(...)", "in", "-", piped=piped)
            self.assertEqual(result.returncode, 2)
            self.assertIn(problem, result.stderr)
        self.assertIn("1 of the piped .dk files is not", duckq("Spawn(...)", "in", "-", piped=f"Else.dk\n{MORE}\n").stderr)

    def test_piped_query(self):
        self.assertEqual(self.lines("// TODO\n", "-"), found("// TODO"))
        self.assertEqual(self.lines('"Spawn"\r\n', "-"), found('"Spawn"'))
        self.assertEqual(self.lines("Spawn(...)", "-", "in", "Player"), [(MORE, 5)])
        self.assertEqual(self.lines("Hand :: _\nRooms += _\n", "-"), [(MORE, 5)])  # A run of statements.
        for args in (["-"], ["-", "in", "-"]):
            self.assertEqual(duckq(*args, piped="").returncode, 2)

    def test_input_is_left_alone_unless_asked_for(self):
        process = subprocess.Popen([options.query, *MODE, "-c", "Spawn(...)"], cwd=FIXTURE, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        try:
            self.assertEqual(process.stdout.read().strip(), "3")  # Answers although the pipe stays open.
            self.assertEqual(process.wait(20), 0)
        finally:
            process.kill()
            process.stdin.close()
            process.stdout.close()

    def test_filters_hide_nothing(self):
        """Looking into every file finds what looking into those that could match does."""
        for query in ("Spawn", "Sp*", "*un*", "Player", "Player.", "Player.Update()", "Get()", "Item* _", "Item* _ :: null",
                      "int _(Item&, ...)", "_ Update(float)", "Spawn(...)", "_.Get()", "?_.Get()", "_..Update(_)", "_ :: _",
                      "_ :: World.Spawn(_)", "_ :: World.Sp*(...)", "return ::_", "_.Rooms += _", "_ += _", "for _ : _", "_.Len",
                      "P{ ... }", "(long)1", "float _ = 2.0", "Player _", "Item _", "_ * _", "_.G*(...)", "Sp*(...)", "*awn(...)", "Play*(...)", "_.Rooms", "_.Update()", "_.*ooms += _",
                      "Core.Missing(...)"):
            for extra in ([], ["-i"]):
                self.assertEqual(found(*extra, query), found(*extra, "--every-file", query), (extra, query))

    def test_or(self):
        self.check(["Spawn(...)", "or", "Update()"], (ITEM, 27), (PLAYER, 15), (MORE, 5), (MORE, 24))
        # Unquoted, the shell gives the words of a query one by one.
        self.check(["_", "::", "Item()", "or", "Update()"], (ITEM, 19), (PLAYER, 15), (MORE, 28))
        # A place that two queries find shows once, and scopes hold for both.
        self.check(["Spawn(...)", "or", "_.Spawn(...)"], (ITEM, 27), (MORE, 5), (MORE, 24))
        self.check(["Spawn(...)", "or", "Update()", "in", PLAYER], (PLAYER, 15))
        result = duckq("-c", "Spawn(...)", "or", "Zebra", "or", "Update()")
        self.assertEqual(result.stdout, "4\n")
        self.assertIn("found Spawn(...) 3, Zebra 0, Update() 1", result.stderr)
        self.assertEqual(duckq("--explain", "Spawn()", "or", "Player").stdout.count("\n"),
                         (duckq("--explain", "Spawn()").stdout + duckq("--explain", "Player").stdout).count("\n"))

    def test_several_scopes(self):
        calls = [(ITEM, 27), (MORE, 5), (MORE, 24)]
        self.check(["Spawn(...)", "in", "Core", MORE], *calls)
        self.check(["Spawn(...)", "in", "Core", "in", MORE], *calls)
        self.check(["Spawn(...)", "not", "in", "Core"], *calls[1:])
        self.check(["Spawn(...)", "not", "in", "Core", "Pick()"], calls[2])
        self.check(["Spawn(...)", "in", "Game", "not", "in", "Pick()"], calls[2])
        self.check(["Spawn(...)", "in", MORE + ":1-10"], calls[1])
        self.assertEqual(self.lines(duckq("Pick()").stdout, "Spawn(...)", "not", "in", "-"), [calls[0], calls[2]])
        files = duckq("list", "files", "not", "in", "Core").stdout
        self.assertIn(PLAYER, files)
        self.assertNotIn(ITEM, files)
        self.assertEqual({h["file"] for h in json.loads(duckq("--json", "list", "functions", "in", "Core").stdout)}, {ITEM})

    def test_paths_to_search_in(self):
        """However a file or folder is written, and from wherever."""
        game = FIXTURE / "Game"
        ways = ["PlayerMore.dk", "./PlayerMore.dk", "../Game/PlayerMore.dk", ".", "./", "../Game", str(game), game.as_posix() + "/",
                str(game / "PlayerMore.dk")]
        if os.name == "nt":
            ways += [game.as_posix().lower(), "/" + game.as_posix()[0].lower() + game.as_posix()[2:]]
        for way in ways:
            self.assertEqual(duckq("-c", "Spawn(...)", "in", way, folder=game).stdout, "2\n", way)
        self.assertEqual(duckq("-c", "Spawn(...)", "in", "..", folder=game).stdout, "3\n")
        outside = duckq("-c", "Spawn(...)", "in", str(game), folder=TEMP.name)
        self.assertEqual(outside.stdout, "2\n", outside.stderr)

    def test_words_that_join_queries(self):
        for args, problem in ((["or", "Spawn"], "`or` needs a query before it"), (["Spawn", "or"], "`or` needs a query after it"),
                              (["Spawn", "or", "or", "Item"], "`or` needs a query before it"), (["in", "Core"], "`in` needs a query before it"),
                              (["Spawn", "in"], "`in` needs a module"), (["Spawn", "not", "in"], "`not in` needs a module"),
                              (["Spawn", "in", "Core", "or", "Item"], "`or` joins queries"), (["Spawn", "in", "Nowhere"], "nothing named Nowhere"),
                              (["-", "in", "-"], "only one")):
            result = duckq(*args, piped="")
            self.assertEqual((result.returncode, result.stdout), (2, ""), args)
            self.assertIn(problem, result.stderr)

    def test_hints(self):
        def note(*args):
            result = duckq(*args)
            self.assertIn(result.returncode, (1, 2), args)
            return result.stderr
        self.assertIn("`*Spaw*` finds", note("Spaw"))
        self.assertIn('`-i "*SPAWN*"` finds', note("SPAWN"))
        self.assertIn("outside the scope", note("Update()", "in", "Core"))
        self.assertIn('"Spawn" or "Update"', note("Spawn\\|Update"))
        self.assertIn('"Spawn" or "Update"', note("Spawn|Update"))
        self.assertIn("goes outside the quotes", note("Spawn in Core"))
        self.assertIn("lines of a file are written", note(PLAYER + ":abc"))
        self.assertIn("not a regular expression", note("Spa.*wn"))
        self.assertEqual(note("Zebra"), "duckq: nothing matches Zebra\n")
        self.assertNotIn("note:", duckq("Spawn(...)").stderr)

    def test_places(self):
        lines = (FIXTURE / PLAYER).read_text(encoding="utf-8").splitlines()

        def printed(*args, folder=None):
            result = duckq(*args, folder=folder)
            self.assertEqual(result.returncode, 0, result.stderr)
            return [(int(m[1]), m[2]) for m in re.finditer(r"^[> ] +(\d+) \| (.*)$", result.stdout, re.M)]
        numbered = list(enumerate(lines, 1))
        for written, first, last in (("3-9", 3, 9), ("3,9", 3, 9), ("20-", 20, len(lines)), ("20,$", 20, len(lines)), ("5-5", 5, 5), ("30-9999", 30, len(lines))):
            self.assertEqual(printed(f"{PLAYER}:{written}"), numbered[first - 1:last], written)
        # One line: the function around it, whichever of its lines it is.
        self.assertEqual(printed(f"{PLAYER}:16"), printed("Update()"))
        self.assertIn("> 16 |", duckq(f"{PLAYER}:16").stdout)
        self.assertEqual(printed(f"{PLAYER}:16:4"), printed(f"{PLAYER}:16"))
        self.assertEqual(printed("-C", "2", f"{PLAYER}:16"), numbered[13:18])
        self.assertEqual(printed("Player.dk:3-9", folder=FIXTURE / "Game"), numbered[2:9])
        self.assertEqual(printed(str(FIXTURE / PLAYER) + ":3-9", folder=TEMP.name), numbered[2:9])
        self.assertEqual(len(printed(f"{PLAYER}:3-9", f"{MORE}:1-4")), 11)
        self.assertIn("Update", duckq(PLAYER).stdout)  # A file alone: its outline.
        for wrong, problem in ((f"{PLAYER}:999", "has only"), (f"{PLAYER}:9-3", "last line comes before"), ("Game/No.dk:3-4", "no file")):
            result = duckq(wrong)
            self.assertEqual(result.returncode, 2)
            self.assertIn(problem, result.stderr)


class ShapesUncached(Shapes):
    def setUp(self):
        MODE[:] = ["--no-cache"]
        self.addCleanup(MODE.clear)


class ShapesServed(Shapes):
    @classmethod
    def setUpClass(cls):
        server = Server(FIXTURE)
        server.__enter__()
        cls.addClassCleanup(server.__exit__)


BIG = copy_fixture("big")
# One function of 400 lines, one of 40, thirty of 100, and a very long line.
LONG = ["// What it is for.", "Huge()", "{"] + ["    Mark(0)" if n in (50, 300) else f"    Step({n})" for n in range(396)] + ["}"]
(BIG / "Game/Huge.dk").write_text("\n".join(
    ["Limits", "#{", "    #int Lives = 3", "    #int Rooms = 9", "}", "", "Mark(int n)", "{", "}", "", "Step(int n)", "{", "}", ""] + LONG +
    ["", "Small()", "{"] + [f"    Step({n})" for n in range(18)] + ["    Mark(1)"] + [f"    Step({n})" for n in range(18)] + ["}", "",
     "Wide()", "{", "    Mark(" + " + ".join(["1"] * 200) + " + Limits.Rooms + " + " + ".join(["2"] * 200) + ")", "}", ""]), encoding="utf-8")
(BIG / "Game/Many.dk").write_text("\n".join(
    line for k in range(30) for line in [f"Many{k}()", "{"] + ["    Often(1)" if n == 60 else f"    Step({n})" for n in range(97)] + ["}", ""]) +
    "\nOften(int n)\n{\n}\n", encoding="utf-8")


class Reading(unittest.TestCase):
    """-r, in a project whose functions do not all fit in one answer."""

    def read(self, *args):
        """Line numbers shown, line numbers marked, the text, and what is said about it."""
        result = duckq("-r", *args, folder=BIG)
        self.assertEqual(result.returncode, 0, result.stderr)
        shown = [(m[1] == ">", int(m[2])) for m in re.finditer(r"^([> ]) +(\d+) \| ", result.stdout, re.M)]
        return [n for _, n in shown], [n for marked, n in shown if marked], result.stdout, result.stderr

    def test_whole_functions(self):
        shown, marked, text, said = self.read("Mark(1)")
        self.assertEqual(len(shown), 40)
        self.assertEqual(len(marked), 1)
        self.assertNotIn("...", text)
        self.assertIn("1 match in 1 function\n", said)

    def test_shared_room(self):
        # One of 400 lines fits by itself.
        shown, marked, text, said = self.read("Mark(0)")
        self.assertEqual((len(shown), len(marked)), (400, 2))
        # Thirty of 100 lines do not: each gives up some, and none is left out.
        shown, marked, text, said = self.read("Often(...)")
        self.assertEqual(len(marked), 30)
        self.assertEqual(len(re.findall(r"^Game/Many.dk:\d+: function Many\d+", text, re.M)), 30)
        self.assertLess(len(text), 25000)
        self.assertIn("30 matches in 30 functions; 3", said)
        self.assertIn("shown in part", said)
        # Everything, when asked.
        shown, marked, text, said = self.read("--full", "Often(...)")
        self.assertEqual((len(shown), len(marked)), (3000, 30))
        self.assertNotIn("in part", said)

    def test_context(self):
        shown, marked, text, _ = self.read("-C", "2", "Mark(0)")
        self.assertEqual(len(shown), 2 + 5 + 5)  # What it is for and its first line, and both matches.
        self.assertEqual(text.count("..."), 2)
        self.assertRegex(text, r"function Huge \(\d+-\d+\)\n")

    def test_every_match_is_accounted_for(self):
        for query in (["_(...)"], ["Step(...)"], ["*a*"], ["Mark(...)", "or", "Often(...)"], ["// What"], ["Limits"]):
            total = len(json.loads(duckq("--json", *query, folder=BIG).stdout))
            _, _, text, said = self.read(*query)
            self.assertIn(f"{total} match", said, query)
            self.assertLess(len(text), 25000, query)
            places = sum(map(int, re.findall(r"(\d+) (?:functions?|other places?)", said)))
            left = sum(map(int, re.findall(r"(\d+) left out", said)))
            self.assertEqual(len(re.findall(r"^\S+\.dk:\d+: ", text, re.M)) + left, places, query)

    def test_places_come_first(self):
        """Every place is listed apart from the code, which a reader may cut short."""
        _, _, text, said = self.read("Lives", "or", "Mark(0)", "or", "Mark(1)")
        listed = dict(re.findall(r"^duckq:   (\S+\.dk): (.*)$", said, re.M))
        for path, line, what in re.findall(r"^(\S+\.dk):(\d+): (?:function|lines) (.+?)(?: \(.*)?$", text, re.M):
            self.assertIn(what, listed[path])
        lines = [int(n) for places in listed.values() for part in places.split("; ") for n in part.split()[0].split(",")]
        _, marked, _, _ = self.read("--full", "Lives", "or", "Mark(0)", "or", "Mark(1)")
        self.assertEqual(lines, marked)
        # One place needs no list, and a long one stops and says so.
        self.assertNotIn("duckq:   ", self.read("Mark(0)")[3])
        said = self.read("*a*")[3]
        self.assertLess(len(said), 2300)
        # Many matches in one function are counted, not all numbered.
        self.assertRegex(self.read("Step(...)")[3], r"\d+,\d+,\d+\+\d+ ")
        # Piped on together with the code, the list adds nothing to the search.
        code = self.read("Mark(0)", "or", "Mark(1)")
        counts = [duckq("-c", "Step(...)", "in", "-", folder=BIG, piped=p).stdout for p in (code[2], code[3] + code[2])]
        self.assertEqual(counts[0], counts[1])

    def test_files(self):
        """-r with a file shows its code; a file too long stops between two functions and says how to read on."""
        _, _, text, said = self.read("Game/Player.dk")
        source = (BIG / "Game/Player.dk").read_text(encoding="utf-8").splitlines()
        self.assertEqual(re.findall(r"^ +\d+ \| (.*)$", text, re.M), source)
        self.assertEqual(said, "")
        path, many = "Game/Many.dk", (BIG / "Game/Many.dk").read_text(encoding="utf-8").splitlines()
        shown, _, text, said = self.read("Many.dk")
        self.assertEqual(shown, list(range(1, len(shown) + 1)))
        self.assertLess(len(text), 25000)
        stops, count, after = map(int, re.search(rf"{path} stops at line (\d+) of (\d+); read on with {path}:(\d+)-", said).groups())
        self.assertEqual((stops, count, after), (len(shown), len(many), len(shown) + 1))
        rest = duckq("-r", f"{path}:{after}-", folder=BIG).stdout
        self.assertEqual([int(n) for n in re.findall(r"^ +(\d+) \| ", rest, re.M)], list(range(after, len(many) + 1)))
        self.assertEqual(self.read("--full", "Many.dk")[0], list(range(1, len(many) + 1)))

    def test_files_and_searches(self):
        # A match in the file is marked there, and not shown again.
        shown, marked, text, said = self.read("Player.dk", "or", "Update", "or", "Mark(1)")
        at = [h["line"] for h in json.loads(duckq("--json", "Update", "in", "Player.dk", folder=BIG).stdout)]
        self.assertEqual(text.count("Game/Player.dk:"), 1)
        self.assertEqual(marked[:len(at)], at)
        self.assertRegex(text, r"Game/(Huge|Many)\.dk:\d+: function")
        # The matches keep their room next to a file that takes all of it, also inside it.
        for args in (["Many.dk", "or", "Mark(0)"], ["Mark(0)", "or", "Many.dk"], ["Many.dk", "or", "Often(...)", "in", "Many.dk"]):
            shown, marked, text, said = self.read(*args)
            self.assertEqual(len(marked), 30 if "Often(...)" in args else 2, args)
            self.assertIn("stops at line", said)
            self.assertLess(len(text), 25000)
        # Lines asked for by number always show, with matches in them marked.
        shown, marked, _, _ = self.read("Huge.dk:1-400", "or", "Mark(0)")
        self.assertEqual((shown[:400], len(marked)), (list(range(1, 401)), 2))
        # Without -r, a file is its outline.
        both = duckq("Player.dk", "or", "Mark(0)", folder=BIG).stdout
        self.assertEqual(both, duckq("Player.dk", folder=BIG).stdout + duckq("Mark(0)", folder=BIG).stdout)
        hits = json.loads(duckq("--json", "Player.dk", "or", "Mark(0)", folder=BIG).stdout)
        self.assertEqual(len(hits), both.count("\n"))

    def test_between_functions(self):
        """A match outside every function shows what is around it, once."""
        shown, marked, text, said = self.read("Lives", "or", "Rooms", "in", "Limits")
        self.assertEqual((shown, marked), ([1, 2, 3, 4, 5], [3, 4]))
        self.assertIn("lines in container Limits", text)
        self.assertIn("1 other place", said)

    def test_piped_on(self):
        """What is read is searched whole, also the lines that are not shown."""
        _, _, text, _ = self.read("-C", "1", "Mark(0)")
        self.assertEqual(duckq("-c", "Step(...)", "in", "-", folder=BIG, piped=text).stdout, "394\n")

    def test_long_lines(self):
        for args in (["Limits.Rooms"], ["-r", "Limits.Rooms"], ["-C", "1", "Limits.Rooms"]):
            line = next(l for l in duckq(*args, folder=BIG).stdout.splitlines() if "Limits.Rooms" in l)
            self.assertLess(len(line), 320, args)
            self.assertEqual(line.count("…"), 2, args)
            self.assertIn("Limits.Rooms", line)
        for args in (["--full", "Limits.Rooms"], ["Game/Huge.dk:1-"], ["--json", "Limits.Rooms"]):
            result = duckq(*args, folder=BIG).stdout
            self.assertIn(" + ".join(["1"] * 200) + " + Limits.Rooms + 2", result, args)

    def test_json(self):
        hits = json.loads(duckq("--json", "-r", "Mark(0)", folder=BIG).stdout)
        self.assertEqual([(h["name"], len(h["marked"]), h["code"].count("\n")) for h in hits], [("Huge", 2, 400)])


class ReadingUncached(Reading):
    def setUp(self):
        MODE[:] = ["--no-cache"]
        self.addCleanup(MODE.clear)


class ReadingServed(Reading):
    @classmethod
    def setUpClass(cls):
        server = Server(BIG).__enter__()
        cls.addClassCleanup(server.__exit__)


class Upkeep(unittest.TestCase):
    """The index and the server after the project changes."""

    def setUp(self):
        self.folder = copy_fixture(self.id().rsplit(".", 1)[-1])

    def ask(self, *args):
        """The results, and how many files were lexed and parsed for them."""
        result = duckq("--json", *args, folder=self.folder, timings=True)
        self.assertIn(result.returncode, (0, 1), result.stderr)
        counts = re.findall(r"\((\d+) files lexed, (\d+) parsed\)", result.stderr)[-1]
        return [(hit["file"], hit["line"]) for hit in json.loads(result.stdout)], tuple(map(int, counts))

    def edit(self, name, old, new):
        path = self.folder / name
        text = path.read_text(encoding="utf-8")
        self.assertIn(old, text)
        path.write_text(text.replace(old, new), encoding="utf-8")

    def test_second_query_reads_nothing(self):
        first, _ = self.ask("Update()")
        self.assertEqual(len(index_files(self.folder)), 1)
        self.assertEqual(self.ask("Update()"), (first, (0, 0)))

    def test_no_cache_leaves_nothing(self):
        duckq("--no-cache", "Player", folder=self.folder)
        self.assertFalse((self.folder / ".duck").exists())

    def changes(self):
        """Each kind of change shows in the next query."""
        self.ask("list", "functions")
        self.assertEqual(self.ask("Renamed()")[0], [])

        self.edit(PLAYER, "Update(float deltaTime)", "Renamed(float deltaTime)")
        self.assertEqual(self.ask("Renamed()"), ([(PLAYER, 15)], (1, 1)))

        (self.folder / "Game/New.dk").write_text("Fresh\n{\n    Renamed()\n    {\n    }\n}\n", encoding="utf-8")
        self.assertEqual(self.ask("Renamed()")[0], [("Game/New.dk", 3), (PLAYER, 15)])

        (self.folder / "Game/New.dk").unlink()
        self.assertEqual(self.ask("Renamed()")[0], [(PLAYER, 15)])

        # A new folder is found by a ** pattern that was searched before.
        (self.folder / "Core/Deep/Er").mkdir(parents=True)
        (self.folder / "Core/Deep/Er/More.dk").write_text("Below\n{\n    int X\n}\n", encoding="utf-8")
        self.assertEqual(self.ask("Below")[0], [("Core/Deep/Er/More.dk", 1)])

        self.edit("Query.dkp", 'sources = ["Core/**/*.dk"]', 'sources = ["Core/*.dk"]')
        self.assertEqual(self.ask("Below")[0], [])

    def test_changes_with_index(self):
        self.changes()

    def test_changes_with_server(self):
        with Server(self.folder):
            self.changes()

    def test_flags_pick_the_code_searched(self):
        project = self.folder / "Query.dkp"
        plain = project.read_text(encoding="utf-8")
        (self.folder / "Core/Flagged.dk").write_text(
            "#if CHEATS\n{\nFlagged #{\nint WithCheats() { return 1 }\n}\n}\n"
            "#else\n{\nFlagged #{\nint Without() { return 1 }\n}\n}\n", encoding="utf-8")

        def found():
            """Those this project compiles; the other one is marked."""
            names = []
            for name in ("WithCheats", "Without"):
                hit, = json.loads(duckq("--json", name + "()", folder=self.folder).stdout)
                self.assertEqual(hit.get("condition"), None if hit.get("compiled", True) else {"WithCheats": "#if CHEATS", "Without": "#else of #if CHEATS"}[name])
                names += [name] if hit.get("compiled", True) else []
            return names
        project.write_text(plain + "[defines]\nCHEATS = false\n[defines.debug]\nCHEATS = true\n", encoding="utf-8")
        self.assertEqual(found(), ["WithCheats"])
        # The source file is unchanged, but its facts are not.
        project.write_text(plain + "[defines]\nCHEATS = false\n", encoding="utf-8")
        self.assertEqual(found(), ["Without"])
        # A change in an included file counts too.
        shared = self.folder / "Query.flags.toml"
        shared.write_text("[defines]\nCHEATS = true\n", encoding="utf-8")
        project.write_text('include = "Query.flags.toml"\n' + plain, encoding="utf-8")
        self.assertEqual(found(), ["WithCheats"])
        shared.write_text("[defines]\nCHEATS = false\n", encoding="utf-8")
        self.assertEqual(found(), ["Without"])

    def test_every_branch_is_searched(self):
        (self.folder / "Core/Flagged.dk").write_text("""#if FAST
{
    Engine
    {
        int Speed
        Go() { Start(1) }
        #if TURBO && !FAST
        {
            Boost() { Start(2) }
        }
        #else
        {
            Boost() { Start(3) }
        }
    }
}
#else
{
    Engine
    {
        int Speed
        Go() { Start(4) }
    }
}
Start(int n)
{
    #if FAST
    {
        int loud = n
    }
    #else
    {
        int loud = 0
    }
    Print(loud)
}
""", encoding="utf-8")
        project = self.folder / "Query.dkp"
        plain = project.read_text(encoding="utf-8")

        def lines(*args):
            """Line to what it is marked with, the same with and without an index."""
            shown = duckq(*args, folder=self.folder)
            self.assertNotIn("does not parse", shown.stderr.replace("Broken.dk:4:1: does not parse", ""))
            self.assertEqual(shown.stdout, duckq("--no-cache", *args, folder=self.folder).stdout)
            return {int(n): mark for n, mark in re.findall(r"^Core/Flagged\.dk:(\d+):.*?(?:  ?\((#[^()]*)\))?$", shown.stdout, re.M)}

        # Without a value for the flags, with FAST off, and with both known.
        for defines, first, other in (("", "#if FAST", "#else of #if FAST"), ("FAST = false\n", "#if FAST, off", ""),
                                      ("FAST = true\nTURBO = true\n", "", "#else of #if FAST, off")):
            project.write_text(plain + ("[defines]\n" + defines if defines else ""), encoding="utf-8")
            calls = lines("Start(...)")
            self.assertEqual(list(calls), [6, 9, 13, 22])
            self.assertEqual((calls[6], calls[22]), (first, other))
            self.assertEqual(lines("int Speed"), {5: first, 21: other})
            self.assertEqual(lines("int loud = _"), {29: first, 33: other})
            self.assertEqual(lines("Start()"), {25: ""})
            self.assertEqual(lines("FAST"), {1: "", 7: first, 27: ""})
            self.assertEqual(list(lines("Flagged.dk")), [3, 5, 6, 9, 13, 19, 21, 22, 25])
        self.assertEqual(lines("Boost()"), {9: "#if TURBO && !FAST, off", 13: ""})

        # Projects that disagree on a flag: it is neither on nor off.
        (self.folder / "Other.dkp").write_text(plain + "[defines]\nFAST = false\nTURBO = true\n", encoding="utf-8")
        self.assertEqual(lines("int Speed"), {5: "#if FAST", 21: "#else of #if FAST"})

    def test_files_by_name(self):
        (self.folder / "Core/Deep").mkdir()
        (self.folder / "Core/Deep/Player.dk").write_text("Diver\n{\n    int Depth\n}\n", encoding="utf-8")
        both = duckq("Player.dk", folder=self.folder).stdout
        self.assertIn("Core/Deep/Player.dk:1:", both)
        self.assertIn("Game/Player.dk:", both)
        self.assertNotIn("PlayerMore", both)
        self.assertEqual(duckq("Deep/Player.dk:3", folder=self.folder).returncode, 0)
        result = duckq("Player.dk:3", folder=self.folder)
        self.assertEqual(result.returncode, 2)
        self.assertIn("\n  Core/Deep/Player.dk:3\n  Game/Player.dk:3\n", result.stderr)
        self.assertEqual([h for h, in [(h["file"],) for h in json.loads(duckq("--json", "Depth", "in", "Player.dk", folder=self.folder).stdout)]], ["Core/Deep/Player.dk"])
        self.assertIn("no file Nobody.dk", duckq("Nobody.dk", folder=self.folder).stderr)
        self.assertIn("only files before it", duckq("Player.dk", "in", "Core", folder=self.folder).stderr)

    def test_container_elsewhere_changes_a_parse(self):
        """Facts of an unchanged file are dropped when a name it uses gets a new meaning."""
        (self.folder / "Game/Use.dk").write_text("Use()\n{\n    Gadget thing(1)\n}\n", encoding="utf-8")
        self.ask("list", "functions")
        (self.folder / "Core/Gadget.dk").write_text("Gadget\n{\n    Gadget(int x)\n    {\n    }\n}\n", encoding="utf-8")
        self.assertEqual(self.ask("Gadget _")[0], [("Game/Use.dk", 3)])
        uncached = duckq("--no-cache", "--json", "Gadget _", folder=self.folder).stdout
        self.assertEqual(duckq("--json", "Gadget _", folder=self.folder).stdout, uncached)

    def test_damaged_index(self):
        expected, _ = self.ask("Update()")
        path = index_files(self.folder)[0]
        whole = path.read_bytes()
        middle = len(whole) // 2
        for damaged in (b"", whole[:20], whole[:middle], whole[:-9], bytes(8) + whole[8:],
                        whole[:middle] + bytes(b ^ 255 for b in whole[middle:middle + 64]) + whole[middle + 64:],
                        whole[:32] + b"\xff" * 8 + whole[40:]):
            path.write_bytes(damaged)
            self.assertEqual(self.ask("Update()")[0], expected, len(damaged))
        self.assertEqual(self.ask("Update()"), (expected, (0, 0)))

    def test_queries_at_once(self):
        expected = duckq("--no-cache", "--json", "Spawn", folder=self.folder).stdout
        running = [subprocess.Popen([options.query, "--json", "Spawn"], cwd=self.folder, stdout=subprocess.PIPE, text=True, encoding="utf-8")
                   for _ in range(8)]
        for process in running:
            self.assertEqual(process.communicate(timeout=60)[0], expected)
        self.assertEqual(self.ask("Spawn")[1][1], 0)
        self.assertEqual([p.name for p in (self.folder / ".duck/index").glob("*.tmp")], [])

    def test_reader_that_leaves(self):
        """As in `duckq ... | head`: the index is still written whole."""
        process = subprocess.Popen([options.query, "list", "functions"], cwd=self.folder, stdout=subprocess.PIPE)
        process.stdout.close()
        process.wait(60)
        self.assertEqual(self.ask("list", "functions")[1], (0, 0))

    def test_server_lifetime(self):
        self.assertEqual(Server(self.folder).stop(), 1)  # None runs yet.
        with Server(self.folder) as server:
            again = duckq("serve", folder=self.folder)
            self.assertEqual(again.returncode, 2)
            self.assertIn("runs already", again.stderr)
            self.assertEqual(self.ask("Update()", "in", "Player")[0], [(PLAYER, 15)])
            # Another folder of the same project, and paths printed from there.
            inner = duckq("Update()", folder=self.folder / "Game")
            self.assertTrue(inner.stdout.startswith("Player.dk:15"), inner.stdout)
            self.assertEqual(server.stop(), 0)
            self.assertEqual(server.process.wait(20), 0)
        self.assertEqual(self.ask("Update()")[0], [(PLAYER, 15)])  # Runs by itself again.


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0], *rest])
