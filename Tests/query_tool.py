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
        # Without a result, as Duck leaves out void, types tell it from a call.
        self.check("Total(_, Item&)", (MORE, 10))
        self.check("Total(Item& first, Item& second)", (MORE, 10))
        self.check("Nope(int, float)")
        result = duckq("Total(Item&, Itme)")
        self.assertEqual(result.returncode, 2)
        self.assertIn("`Itme` is not a type this project knows", result.stderr)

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

    # Lines asked for by number leave less room, but what is left is for the rest.
    def test_room_beside_lines(self):
        big = (BIG / "Game/Many.dk").read_text(encoding="utf-8").splitlines(True)
        taken, last = 0, 0
        while taken < 16000:
            taken += len(big[last]) + 8
            last += 1
        shown, marked, text, said = self.read(f"Game/Many.dk:1-{last}", "or", "Update()")
        self.assertNotIn("left out", said)
        self.assertIn("Player.Update", text)
        self.assertLess(len(text), 25000)
        while taken < 26000:
            taken += len(big[last]) + 8
            last += 1
        shown, marked, text, said = self.read(f"Game/Many.dk:1-{last}", "or", "Update()")
        self.assertIn("left out. The lines asked for take most of the answer: search again without them", said)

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


UNIT, BOSS, MAIN = "Core/Unit.dk", "Game/Boss.dk", "Game/Main.dk"


class Links(unittest.TestCase):
    """What the compiler knows of QueryLinks: two modules, and two projects that
    differ in a flag. Runs with an index, which the first question writes."""

    def setUp(self):
        self.folder = Path(tempfile.mkdtemp(dir=TEMP.name)).resolve() / "links"
        shutil.copytree(SOURCE.parent / "QueryLinks", self.folder, ignore=shutil.ignore_patterns(".duck"))

    def ask(self, *args):
        result = duckq("--json", *args, folder=self.folder)
        self.assertIn(result.returncode, (0, 1), result.stderr)
        return json.loads(result.stdout)

    def uses(self, *args):
        """(file, line, column, how) of each certain use, and (file, line, reason) of the others."""
        all = self.ask(*args)
        return ([(u["file"], u["line"], u["column"], " ".join(u["uses"])) for u in all if u["certain"]],
                [(u["file"], u["line"], u["reason"]) for u in all if not u["certain"]])

    def edit(self, file, old, new):
        path = self.folder / file
        text = path.read_text(encoding="utf-8")
        self.assertIn(old, text)
        path.write_text(text.replace(old, new, 1), encoding="utf-8")

    def test_field(self):
        self.assertEqual(self.uses("uses", "Unit.Health"), ([
            (UNIT, 16, 9, "read write"), (UNIT, 25, 12, "read"), (UNIT, 28, 12, "write"), (UNIT, 39, 14, "write"),
            (BOSS, 9, 9, "write"), (BOSS, 15, 19, "read"), (BOSS, 22, 25, "read"), (MAIN, 25, 23, "read"), (MAIN, 47, 16, "read")], []))
        self.assertEqual(self.uses("uses", "Unit.Health", "as", "write", "in", "Game")[0], [(BOSS, 9, 9, "write")])
        self.assertEqual(self.uses("uses", "Unit.Health", "as", "write,", "read", "not", "in", "Core")[0][0], (BOSS, 9, 9, "write"))

    def test_container(self):
        self.assertEqual(self.uses("uses", "Unit")[0], [
            (UNIT, 11, 5, "type field"), (UNIT, 36, 5, "type result"), (UNIT, 38, 9, "type local"), (BOSS, 3, 8, "parent"),
            (BOSS, 14, 14, "reference"), (MAIN, 21, 6, "type parameter")])
        self.assertEqual(self.uses("uses", "Registry")[0], [
            (UNIT, 40, 9, "path"), (BOSS, 1, 7, "using"), (MAIN, 37, 14, "path"), (MAIN, 37, 28, "path"), (MAIN, 42, 28, "path")])

    def test_others(self):
        for name, expected in {
            "Tier.High": [(MAIN, 42, 21, "read")],
            "Registry.Most": [(MAIN, 37, 37, "read")],
            "Unit.Alive": [(MAIN, 31, 13, "read"), (MAIN, 32, 14, "write")],
            "Twice": [(MAIN, 8, 21, "call")],
            "Double()": [(MAIN, 41, 17, "value")],
            "Scale": [(MAIN, 26, 5, "call")],
        }.items():
            self.assertEqual(self.uses("uses", name), (expected, []), name)

    def test_local_by_place(self):
        """`health` is four different ones; a use and the declaration name the same."""
        expected = [(MAIN, 26, 11, "reference"), (MAIN, 28, 21, "read"), (MAIN, 32, 22, "read")]
        for place in ("25:9", "26:11", "32:24"):
            self.assertEqual(self.uses("uses", "Main.dk:" + place), (expected, []), place)
        result = duckq("uses", "Main.dk:26", folder=self.folder)
        self.assertEqual(result.returncode, 2)
        self.assertIn("Scale at 5, health at 11", result.stderr)
        result = duckq("uses", "health", folder=self.folder)
        self.assertEqual(result.returncode, 1)
        self.assertIn("4 locals", result.stderr)

    def test_calls_that_may_reach_an_override(self):
        certain, maybe = self.uses("callers", "Unit.Update()")
        self.assertEqual(certain, [(BOSS, 14, 19, "call"), (MAIN, 23, 10, "call")])
        self.assertEqual(maybe, [(MAIN, 24, "a call of any method named Update")])
        # this.Unit.Update() never runs the override.
        self.assertEqual(self.uses("callers", "Boss.Update()"), ([], [
            (MAIN, 23, "a call of Unit.Update, which it overrides"), (MAIN, 24, "a call of any method named Update")]))
        self.assertEqual(self.uses("callers", "Boss.Update()", "--exact"), ([], []))

    def test_callers_and_calls(self):
        text = duckq("callers", "Boss()", folder=self.folder).stdout
        self.assertEqual(text, "Game/Boss.dk:7: constructor Boss.Boss(int health)\n"
                               "  Game/Boss.dk:19: test Boss.StartsWithItsHealth  at 21 (19-23)\n"
                               "  Game/Main.dk:35: function Main  at 38 (35-52)\n")
        calls = self.ask("calls", "Tick()")
        self.assertEqual([(c["name"], c["at"], c["certain"]) for c in calls], [
            ("..Update", [24], True), ("Scale", [26], True), ("Unit.Alive", [31, 32], True), ("Unit.Update", [23], True), ("Boss.Update", [23], False)])
        # A caller stands for all of its code in a pipe.
        piped = duckq("Print(_)", "in", "-", folder=self.folder, piped=text).stdout
        self.assertEqual(len(piped.splitlines()), 4, piped)

    def test_what_and_members(self):
        what, = self.ask("what", "Boss.Update")
        self.assertEqual((what["overrides"], what["uses"], what["maybe"], what["module"]), ("Unit.Update", {}, 2, "game"))
        self.assertEqual(self.ask("what", "Unit.Hurt")[0]["comment"], "// Takes health away.")
        members = self.ask("members", "Boss")
        self.assertEqual([m["name"] for m in members if not m["inherited"]], ["Boss.Phases", "Boss.Boss", "Boss.Update", "Boss.StartsWithItsHealth"])
        self.assertEqual([m["name"] for m in members if m["inherited"]],
                         ["Unit.Health", "Unit.Rank", "Unit.Target", "Unit.Hurt", "Unit.Update", "Unit.Alive"])
        self.assertEqual([m["name"] for m in members if m.get("overridden")], ["Unit.Update"])
        self.assertEqual([(m["name"], m["type"]) for m in self.ask("members", "Tier")], [("Tier.Low", "0"), ("Tier.High", "10")])

    def test_only_some_builds(self):
        hurt = {u["line"]: u.get("onlyIn") for u in self.ask("uses", "Hurt()")}
        self.assertEqual(hurt, {21: None, 50: "Cheats.dkp"})
        self.edit("Cheats.dkp", "CHEATS = true", "CHEATS = false")
        self.assertEqual(self.uses("uses", "Hurt()"), ([(UNIT, 21, 9, "call")], [(MAIN, 50, "not compiled here, in #if CHEATS (CHEATS = false)")]))

    def test_says_whether_it_is_all(self):
        def summary(*args):
            return duckq(*args, folder=self.folder).stderr

        self.assertIn("; complete here, as all ", summary("uses", "Unit.Health"))
        for args in (["--exact", "uses", "Unit.Health"], ["uses", "Unit.Heal*"]):
            self.assertIn("; only what is certain, nothing else was looked for\n", summary(*args))
        update = summary("callers", "Update()")
        self.assertRegex(update, r"duckq: \d files have or call one:\n(  \d .*: .*\n)+")
        self.assertIn(UNIT, update)
        self.assertNotIn("files have or", summary("callers", "Hurt()"))
        self.assertNotIn("files have or", summary("-c", "callers", "Update()"))
        self.edit(UNIT, "    Update(", "    Unused()\n    {\n    }\n\n    Update(")
        self.assertIn("Unused(): 0 calls; complete here, as the 1 place that says Unused is accounted for\n", summary("callers", "Unused()"))
        self.edit(MAIN, "    Print(next.Health)", "    nothing.Here()\n    Print(next.Health)")
        for name in ("Unused()", "Update()"):  # What a function with errors does is not all known.
            self.assertNotIn("complete here", summary("callers", name))

    def test_code_left_out(self):
        """What no build compiles is counted apart, with the flags that leave it out."""
        self.assertIn("Hurt(): 2 calls in 2 files, 1 of them only in some builds, in #if CHEATS; complete here, as all 3 places that say Hurt are accounted for\n", duckq("callers", "Hurt()", folder=self.folder).stderr)
        self.assertNotIn("not compiled", duckq("calls", "Main()", folder=self.folder).stderr)
        self.edit("Cheats.dkp", "CHEATS = true", "CHEATS = false")
        for project in ("Cheats.dkp", "Links.dkp"):
            self.edit(project, "CHEATS = false", "CHEATS = false\nLEVEL = 3")
        self.edit(MAIN, "    boss.Hurt(99)\n}", """    boss.Hurt(99)
    Print(Hurt)
}
#if !CHEATS
{
    #if LEVEL > 5 && !CHEATS
    {
        boss.Hurt(1)
        boss.Hurt(2)
    }
}
#else
{
    boss.Hurt(3)
}""")
        path = self.folder / MAIN
        path.write_text(path.read_text() + "\n#if CHEATS\n{\n    Later\n    #{\n        Hurt(int n)\n        {\n        }\n    }\n}\n")
        declared = next(i for i, line in enumerate(path.read_text().splitlines(), 1) if "Hurt(int n)" in line)
        cheats, level, other = "#if CHEATS (CHEATS = false)", "#if LEVEL > 5 && !CHEATS (LEVEL = 3, CHEATS = false)", "#else of #if !CHEATS (CHEATS = false)"
        calls = [(MAIN, 50, cheats), (MAIN, 57, level), (MAIN, 58, level), (MAIN, 63, other)]
        sure = [(UNIT, 21, 9, "call")]
        for query in (["callers", "Hurt()"], ["callers", "Unit.Hurt"]):
            self.assertEqual(self.uses(*query), (sure, [(f, l, "not compiled here, in " + c) for f, l, c in calls]))
        off = [u for u in self.ask("uses", "Hurt()") if not u["certain"]]
        self.assertEqual([(u["line"], u["uses"]) for u in off], [(50, ["call"]), (51, []), (57, ["call"]), (58, ["call"]), (63, ["call"]), (declared, ["declaration"])])
        self.assertTrue(all(u["compiled"] is False for u in off))
        self.assertEqual({u["condition"] for u in off}, {c.split(" (")[0] for c in (cheats, level, other)})
        result = duckq("callers", "Hurt()", folder=self.folder)
        self.assertIn(f"Hurt(): 1 call in 1 file, and 4 not compiled: 1 in {other}, 1 in {cheats}, 2 in {level}\n", result.stderr)
        self.assertIn(f"not compiled here, in {level}, found by name:\n  {MAIN}:35: function Main  at 57, 58 (", result.stdout)
        self.assertNotIn("maybe", result.stdout + result.stderr)
        self.assertEqual(self.uses("--exact", "callers", "Hurt()"), (sure, []))
        self.assertEqual(duckq("-c", "callers", "Hurt()", folder=self.folder).stdout, "1\n")
        notes = duckq("calls", "Main()", folder=self.folder).stderr
        for lines, condition in (("49-52", cheats), ("56-59", level), ("62-64", other)):
            self.assertIn(f"Main has code that is not compiled, so what it calls there is not listed: lines {lines}, {condition}\n", notes)

    def test_function_with_errors(self):
        """What comes before the error is known; the rest is found by name."""
        self.edit(MAIN, "    Print(next.Health)", "    nothing.Here()\n    Print(next.Health)")
        certain, maybe = self.uses("uses", "Unit.Health")
        self.assertIn((MAIN, 25, 23, "read"), certain)  # Another function of the file.
        self.assertEqual(maybe, [(MAIN, 48, "in a function with errors")])
        result = duckq("uses", "Unit.Health", folder=self.folder)
        self.assertIn("maybe, in a function with errors:\n  Game/Main.dk:48:16: Print(next.Health)", result.stdout)
        self.assertIn("1 function has errors", result.stderr)
        self.assertEqual(duckq("check", folder=self.folder).returncode, 1)

    def test_broken_files(self):
        self.edit(MAIN, "    Scale(health)", "    Scale( {")  # It crashed the parser once.
        certain, maybe = self.uses("uses", "Unit.Health")
        self.assertEqual([c[0] for c in certain], [UNIT] * 4)
        self.assertEqual(set(m[:2] for m in maybe), {(BOSS, 9), (BOSS, 15), (BOSS, 22), (MAIN, 25), (MAIN, 47)})
        self.assertIn((MAIN, 25, "the file does not parse"), maybe)

    def test_broken_declarations(self):
        self.edit(UNIT, "    Tier Rank = Tier.Low", "    Tear Rank = Tier.Low")
        certain, maybe = self.uses("uses", "Health")
        self.assertEqual(certain, [])
        self.assertEqual(len(maybe), 10)  # Its declaration too.
        self.assertIn("found by name only", duckq("uses", "Health", folder=self.folder).stderr.lower())

    def test_unknown_names(self):
        result = duckq("uses", "Nobody", folder=self.folder)
        self.assertEqual((result.returncode, result.stdout), (1, ""))
        self.assertIn("Nobody is not declared", result.stderr)
        self.assertIn("there is Unit.Hurt", duckq("calls", "Thing.Hurt()", folder=self.folder).stderr)
        for wrong, message in ((("uses", "Unit", "as", "bar"), "read, write"), (("callers", "Tier"), "has no callers"),
                               (("uses", "Spawn(1)"), "takes a name"), (("callers", "Unit", "as", "read"), "goes with `uses`")):
            result = duckq(*wrong, folder=self.folder)
            self.assertEqual(result.returncode, 2, wrong)
            self.assertIn(message, result.stderr)
        # A word alone is still a name to look for.
        self.assertIn("nothing matches uses", duckq("uses", folder=self.folder).stderr)

    def test_edits_are_seen(self):
        self.assertEqual(len(self.uses("uses", "Registry.Count")[0]), 2)
        self.edit(BOSS, "        Phases += Health", "        Phases += Registry.Count")
        self.assertEqual([u[0] for u in self.uses("uses", "Registry.Count")[0]], [UNIT, BOSS, MAIN])
        # A file added moves the others' places in the plan.
        (self.folder / "Core/Added.dk").write_text("Added()\n{\n    Registry.Count = 1\n}\n", encoding="utf-8")
        self.assertEqual([u[0] for u in self.uses("uses", "Registry.Count")[0]], ["Core/Added.dk", UNIT, BOSS, MAIN])

    def test_rechecks_match_a_full_check(self):
        """Only edited files are read again, so after each edit everything is
        compared with a check that keeps nothing."""
        def same(step):
            for question in (("check",), ("uses", "*"), ("callers", "*()")):
                kept, full = duckq("--json", *question, folder=self.folder), duckq("--no-cache", "--json", *question, folder=self.folder)
                self.assertEqual(kept.stdout, full.stdout, (step, question))
        same("start")
        for step in (
            (MAIN, "    Print(next.Health)", "    Print(next.Health + 1)"),
            (MAIN, "    Print(next.Health + 1)", "\n    Print(next.Helth)"),             # An error, and lines moved.
            (BOSS, "        Phases += Health", "        Phases += Registry.Count"),    # Another file; the error stays.
            (MAIN, "\n    Print(next.Helth)", "    Print(next.Health)"),
            (UNIT, "        Hurt(1)", "        Hurt(2)"),
            (UNIT, "// Takes health away.", "// Takes health away.\n    //"),          # Declarations move.
            (UNIT, "    Hurt(int amount)", "    Hurt(long amount)"),                   # One changes.
            (UNIT, "    Hurt(long amount)", "    Hurt(int amount)"),
            (MAIN, "macro Twice(int n)\n{\n    n * 2", "macro Twice(int n)\n{\n    n * Double(2)"),
            (UNIT, "    Tier Rank = Tier.Low", "    Tear Rank = Tier.Low"),            # A declaration breaks,
            (UNIT, "    Tear Rank = Tier.Low", "    Tier Rank = Tier.High"),           # and works again.
        ):
            self.edit(*step)
            same(step)

    def test_tasks_need_the_whole_module(self):
        """Whether a task may use a static depends on functions in other files."""
        (self.folder / "Game/Work.dk").write_text("Work\n#{\n    int [] Jobs\n    int Done = 0\n}\n\nServe()\n{\n"
                                                  "    worker : P{ Work.Done += 1 }\n    worker.Join()\n}\n", encoding="utf-8")
        self.assertEqual(self.ask("check"), [])
        self.edit(BOSS, "        Phases += Health", "        Work.Done = Work.Done + Health")
        self.assertEqual({e["file"] for e in self.ask("check")}, {"Game/Work.dk"})
        self.edit(BOSS, "        Work.Done = Work.Done + Health", "        Phases += Health")
        self.assertEqual(self.ask("check"), [])

    def test_check(self):
        self.assertEqual(duckq("check", folder=self.folder).returncode, 0)
        self.edit(BOSS, "        Health = health", "        Health = helth")
        self.edit(MAIN, "    boss.Hurt(99)", "    boss.Hurt(99, 1)")
        errors = self.ask("check")
        self.assertEqual([(e["file"], e["line"], len(e["builds"])) for e in errors], [(BOSS, 9, 2), (MAIN, 50, 1)])
        self.assertEqual([e["line"] for e in self.ask("check", "in", "Boss.dk")], [9])

    def test_file_that_fails_to_lex(self):
        self.edit("Links.dkp", "CHEATS = false", "")  # #if CHEATS is an error then; it crashed once.
        self.assertIn("'CHEATS' is not defined here", duckq("check", folder=self.folder).stdout)


class LinksWithoutIndex(Links):
    def setUp(self):
        super().setUp()
        MODE.append("--no-cache")
        self.addCleanup(MODE.remove, "--no-cache")


class LinksWithServer(Links):
    def setUp(self):
        super().setUp()
        server = Server(self.folder)
        server.__enter__()
        self.addCleanup(server.__exit__, None, None, None)


class KeptLinks(unittest.TestCase):
    def test_kept_between_runs(self):
        folder = Path(tempfile.mkdtemp(dir=TEMP.name)).resolve() / "links"
        shutil.copytree(SOURCE.parent / "QueryLinks", folder, ignore=shutil.ignore_patterns(".duck"))

        def builds(*args):
            result = duckq("--json", *args, folder=folder, timings=True)
            return int(re.search(r"check (\d+) module builds", result.stderr)[1]), result.stdout
        made, expected = builds("uses", "Unit.Health")
        self.assertEqual(made, 4)
        self.assertEqual(builds("uses", "Unit.Health"), (0, expected))
        # An edit inside a body is no news to the modules that use this one.
        unit = folder / UNIT
        text = unit.read_text(encoding="utf-8")
        unit.write_text(text.replace("Hurt(1)", "Hurt(11)"), encoding="utf-8")
        self.assertEqual(builds("uses", "Unit.Health"), (2, expected))
        # Nor are other line numbers, but places are the new ones.
        unit.write_text("// One more line.\n" + text, encoding="utf-8")
        made, moved = builds("uses", "Unit.Health")
        self.assertEqual(made, 2)
        self.assertEqual({u["of"]["line"] for u in json.loads(moved)}, {10})
        self.assertEqual(builds("uses", "Unit.dk:10"), (0, moved))
        self.assertEqual(json.loads(builds("uses", "Unit.dk:37:11")[1])[0]["file"], MAIN)
        unit.write_text(text.replace("Hurt(int amount)", "Hurt(int by)").replace("-= amount", "-= by"), encoding="utf-8")
        self.assertEqual(builds("uses", "Unit.Health")[0], 4)
        for path in (folder / ".duck/index").glob("*.dkqc"):
            whole = path.read_bytes()
            for damaged in (b"", whole[:40], whole[:-5], whole[:200] + bytes(b ^ 255 for b in whole[200:208]) + whole[208:]):
                path.write_bytes(damaged)
                self.assertEqual(builds("uses", "Unit.Health")[1], duckq("--no-cache", "--json", "uses", "Unit.Health", folder=folder).stdout)

    # Only the parts a question needs are read, so damage shows late: while
    # answering, or when an edit needs what other modules declare.
    def test_damage_anywhere(self):
        folder = Path(tempfile.mkdtemp(dir=TEMP.name)).resolve() / "links"
        shutil.copytree(SOURCE.parent / "QueryLinks", folder, ignore=shutil.ignore_patterns(".duck"))
        questions = [("uses", "Unit.Health"), ("calls", "*Update()"), ("members", "Unit"), ("what", "Unit.dk:9")]
        expected = [duckq("--no-cache", *q, folder=folder) for q in questions]
        duckq("check", folder=folder)
        unit = folder / UNIT
        text = unit.read_text(encoding="utf-8")
        kept = {path: path.read_bytes() for path in (folder / ".duck/index").glob("*.dkqc")}
        self.assertTrue(kept)
        for part in range(12):
            for path, whole in kept.items():
                at = len(whole) * part // 12
                path.write_bytes(whole[:at] + bytes(b ^ 255 for b in whole[at:at + 64]) + whole[at + 64:])
            question = part % len(questions)
            got = duckq(*questions[question], folder=folder)
            self.assertEqual((got.returncode, got.stdout, got.stderr), (expected[question].returncode, expected[question].stdout, expected[question].stderr), part)
            for path, whole in kept.items():
                at = len(whole) * part // 12
                path.write_bytes(whole[:at] + bytes(b ^ 255 for b in whole[at:at + 64]) + whole[at + 64:])
            unit.write_text(text.replace("Hurt(1)", f"Hurt({part + 2})"), encoding="utf-8")
            got = duckq(*questions[question], folder=folder)
            self.assertEqual(got.stdout, duckq("--no-cache", *questions[question], folder=folder).stdout, part)
            unit.write_text(text, encoding="utf-8")


# Names of members that a container only inherits, found in the compiler's order.
class Inherited(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.folder = Path(tempfile.mkdtemp(dir=TEMP.name)).resolve() / "inherited"
        cls.folder.mkdir()
        (cls.folder / "I.dkp").write_text('version = 1\n[project]\nname = "I"\nentry = "i"\n[modules.i]\nsources = ["I.dk"]\n', encoding="utf-8")
        (cls.folder / "I.dk").write_text("""Base
{
    int Get() { return 1 }
    int Deep = 1
    Base() { Deep = 2 }
}
Left : Base
{
    int Own = 2
}
Right : Base
{
    int Get() { return 3 }
}
Kid : Left, Right
{
    int Mine = 1
}
Grandkid : Right
{
}
Main()
{
    Kid k()
    Print(k.Get())
    Print(k.Deep)
}
""", encoding="utf-8")

    def ask(self, *args):
        result = duckq("--json", *args, folder=self.folder)
        return json.loads(result.stdout), result

    def test_names(self):
        self.assertEqual(duckq("check", folder=self.folder).returncode, 0)
        for asked, name, line in (("Kid.Deep", "Base.Deep", 4), ("Kid.Get()", "Base.Get", 3), ("Kid.Own", "Left.Own", 9), ("Grandkid.Get", "Right.Get", 13), ("Grandkid.Dee*", "Base.Deep", 4)):
            found, result = self.ask("what", asked)
            self.assertEqual([(f["name"], f["line"]) for f in found], [(name, line)], asked)
            self.assertIn(f"{asked} is inherited: {name}", result.stderr)
        found, result = self.ask("uses", "Kid.Deep")
        self.assertEqual((result.returncode, [f["line"] for f in found]), (0, [5, 26]))
        self.assertEqual([f["line"] for f in self.ask("callers", "Kid.Get()")[0] if f["certain"]], [25])

    def test_not_inherited(self):
        for asked in ("Kid.Nope", "Kid.Deep()", "Kid.Base()", "Nobody.Deep", "Right.Own", ".Deep"):
            result = duckq("uses", asked, folder=self.folder)
            self.assertEqual(result.returncode, 1, asked)
            self.assertIn("is not declared", result.stderr, asked)

    def test_members_in_order(self):
        found, _ = self.ask("members", "Kid")
        self.assertEqual([(m["name"], m.get("overridden", False)) for m in found],
                         [("Kid.Mine", False), ("Left.Own", False), ("Base.Get", False), ("Base.Deep", False), ("Right.Get", True)])


class Editing(unittest.TestCase):
    def setUp(self):
        self.folder = copy_fixture(self._testMethodName)

    def ask(self, *args, piped=None, status=0):
        result = duckq(*args, folder=self.folder, piped=piped)
        self.assertEqual(result.returncode, status, (args, result.stderr, result.stdout))
        return result.stdout

    def test_create_and_append(self):
        path = self.folder / "Mardra.dk"
        source = "// Mardra\nMardra\n{\n}\n"
        self.ask("write", "--dry-run", path.name, piped=source)
        self.assertFalse(path.exists())
        self.ask("write", path.name, piped=source)
        self.ask("write", path.name, "Oops", status=2)
        self.ask("append", path.name, piped="T{\n}\n")
        self.assertEqual(path.read_bytes(), (source + "T{\n}\n").encode())
        self.ask("write", "--force", path.name, "Main() {}")
        self.assertEqual(path.read_bytes(), b"Main() {}\n")

    def test_edit_by_name(self):
        path = self.folder / PLAYER
        with Server(self.folder):
            self.ask("-F", "Speed +=", "in", "Player.Update()")
            original = path.read_bytes()
            args = ("Player.Update()", "Speed += deltaTime", "Speed -= deltaTime")
            preview = self.ask("replace", "--dry-run", *args)
            self.assertIn("-        Speed += deltaTime\n+        Speed -= deltaTime", preview)
            self.assertEqual(path.read_bytes(), original)
            self.ask("replace", *args)
            self.ask("before", "StartsWithOneRoom()", piped="    NewTest()\n    {\n    }\n")
            self.ask("after", "Player.Update()", "    // done")
            self.assertIn("    }\n    // done\n}", path.read_text())
            self.assertIn("    }\n    StartsWithOneRoom()", path.read_text())
            self.ask("-F", "Speed +=", "in", "Player.dk", status=1)
            self.assertIn("Speed -= deltaTime", self.ask("-F", "-i", "-r", "SPEED -=", "in", "Player.dk"))
            self.ask("Player.NewTest()")

    def test_literal_insert_without_project(self):
        path = self.folder / "Broken.dk"
        path.write_text("Load(Unknown& x)\nEachFootstepPlaysOneVoice()\nLoad(Unknown& y)\n")
        self.ask("before", "--match", "Load(", path.name, "oops", status=2)
        self.ask("before", "--match", "EachFootstepPlaysOneVoice()", path.name, piped="NewTest() {}\n")
        self.ask("after", "--match", "Load(", "Broken.dk:1-1", "// here")
        self.assertEqual(path.read_text().splitlines()[1:4], ["// here", "NewTest() {}", "EachFootstepPlaysOneVoice()"])

    def test_function_boundaries(self):
        path = self.folder / "Compact.dk"
        source = "Box { Open() {} Close() {} }\n"
        path.write_text(source)
        self.ask("write", "-p", path.name, "Box.Open()", "Open() {}", status=2)
        self.assertEqual(path.read_text(), source)
        source = "Open() {}\nOpen(int i) {}\n"
        path.write_text(source)
        self.ask("write", "-p", path.name, "Open()", "Open() {}", status=2)
        self.assertEqual(path.read_text(), source)
        path.write_text("Open() {}\nClose() {}\n")
        self.ask("write", "-p", path.name, "Open()", piped="Open()\n{\n}\n")
        self.assertEqual(path.read_text(), "Open()\n{\n}\nClose() {}\n")

    def test_exact_lines(self):
        path = self.folder / PLAYER
        path.write_bytes(b"\xef\xbb\xbfone\r\ntwo\r\nthree\r\nfour")
        self.ask("write", "Player.dk:2-3", piped="a\nb\n")
        self.ask("before", "Player.dk:1", "// start")
        self.ask("after", "Player.dk:5", "// end")
        self.assertEqual(path.read_bytes(), b"\xef\xbb\xbf// start\r\none\r\na\r\nb\r\nfour\r\n// end\r\n")

    def test_guarded_replacements(self):
        path = self.folder / "Test.dkp"
        source = b'  "Source/Mark.dk",\r\n  "Source/Mark.dk",\r\n'
        path.write_bytes(source)
        self.ask("replace", path.name, "Missing", "x", status=2)
        self.ask("replace", path.name, "Mark", "x", status=2)
        self.assertEqual(path.read_bytes(), source)
        self.ask("replace", "--all", path.name, "Mark", piped="Mardra\n")
        self.assertEqual(path.read_bytes(), source.replace(b"Mark", b"Mardra"))

    def test_refuse_bad_targets(self):
        path = self.folder / PLAYER
        original = path.read_bytes()
        for target in ("Player.dk:0", "Player.dk:4:2", "Player.dk:3-999", "Player.dk:12-2", "Missing()"):
            self.ask("write", target, "oops", status=2)
        self.ask("write", "Player.dk:4", piped="", status=2)
        self.assertEqual(path.read_bytes(), original)

    def test_literal_search(self):
        self.assertEqual(self.ask("write", "in", PLAYER, "-c", status=1).strip(), "0")
        self.ask("append", PLAYER, "// check Player.dk check")
        for needle in ("check", "Player.dk", "// check", "T.AreEqual(", "Speed +="):
            self.assertEqual(self.ask("-F", "-c", needle, "in", PLAYER).strip(), "1")
        self.assertEqual(self.ask("-F", "-c", "Speed +=", "or", "T.AreEqual(", "in", PLAYER).strip(), "2")

    def test_index_follows_edits(self):
        path = self.folder / PLAYER
        project = self.folder / "Query.dkp"  # Lists one file by name too.
        project.write_text(project.read_text().replace('"Game/**/*.dk"', '"Game/**/*.dk", "Game/Player.dk"'))
        name = "Player.Update()"
        self.ask(name)  # Writes the index.
        self.ask("replace", name, "Speed +=", "Speed -=")
        # Saving touched the folder, but it holds the same files as before.
        self.assertNotIn("read projects", duckq(name, folder=self.folder, timings=True).stderr)
        # Lines the index knows no longer hold: another program moved them.
        path.write_text("// One\n// Two\n" + path.read_text())
        self.ask("replace", name, "Speed -=", "Speed *=")
        self.assertIn("Speed *=", self.ask(name))
        self.ask("write", "Game/Added.dk", piped="Added()\n{\n    int n = 1\n}\n")
        self.ask("replace", "Added()", "n = 1", "n = 2")
        self.assertIn("n = 2", self.ask("Added()"))
        (self.folder / "Game/Added.dk").rename(self.folder / "Game/Moved.dk")
        self.ask("replace", "Added()", "n = 2", "n = 3")
        self.assertIn("n = 3", (self.folder / "Game/Moved.dk").read_text())
        (self.folder / "Game/Moved.dk").unlink()
        self.ask("replace", "Added()", "n = 3", "n = 4", status=2)
        for file in index_files(self.folder):
            file.write_bytes(file.read_bytes()[:200])
        self.ask("replace", name, "Speed *=", "Speed +=")


    def test_encodings(self):
        path = self.folder / PLAYER
        original = path.read_bytes()

        def pipe(data, *args):
            result = subprocess.run([options.query, *args], cwd=self.folder, capture_output=True, input=data, timeout=60)
            return result.returncode, result.stderr.decode("utf-8")

        text = "// caf\u00e9 \u2014 \u20ac"
        old = text.encode("cp1252")
        refused = [(b"// ok\n// a\x97b\n", "line 2 of the text is not UTF-8 (byte 0x97)"), (b"\xc0\xaf", "0xC0"), (b"\xed\xa0\x80", "0xED"),
                   (b"\xf4\x90\x80\x80", "0xF4"), (b"\xe2\x82", "0xE2"), (text.encode("utf-16"), "looks like UTF-16"), (text.encode("utf-16-le"), "looks like UTF-16")]
        for data, reason in refused:
            for args in (["append", PLAYER], ["append", "--dry-run", PLAYER], ["write", "--force", PLAYER], ["replace", "Player.Update()", "Speed +="]):
                status, error = pipe(data, *args)
                self.assertEqual(status, 2, (data, args))
                self.assertIn(reason, error)
        self.assertIn("--encoding windows-1252", pipe(old, "append", PLAYER)[1])
        for data, encoding in ((old, "utf16"), (text.encode(), "windows-1252"), (b"a\x81", "windows-1252"), (b"\x00\xd8", "utf16"), (b"\x00\x00", "utf16"), (old, "latin")):
            self.assertEqual(pipe(data, "append", "--encoding", encoding, PLAYER)[0], 2, (data, encoding))
        self.ask("append", "--encoding", "raw", PLAYER, "// x", status=2)
        self.assertEqual(path.read_bytes(), original)

        smile = "// \U0001f600"
        for data, args, want in ((text.encode(), [], text), (old, ["--encoding", "windows-1252"], text), (text.encode("utf-16"), ["--encoding", "utf16"], text),
                                 (smile.encode("utf-16-le"), ["--encoding", "utf16"], smile), (b"\xfe\xff" + smile.encode("utf-16-be"), ["--encoding", "utf16"], smile)):
            self.assertEqual(pipe(data, "write", "--force", *args, PLAYER), (0, ""))
            self.assertEqual(path.read_bytes(), want.encode() + b"\n")
        self.assertEqual(pipe(old, "append", "--encoding", "raw", PLAYER)[0], 0)
        self.assertTrue(path.read_bytes().endswith(old + b"\n"))
        # Fixing such a file stays possible, and it says what is wrong with it.
        status, error = pipe(text.encode(), "write", "Player.dk:2")
        self.assertEqual(status, 0)
        self.assertIn("line 2 of", error)
        self.assertEqual(pipe(b"// fine", "append", PLAYER), (0, ""))


    def test_comment_above(self):
        path = self.folder / "Box.dk"
        path.write_bytes(b"Box\n{\n    // Opens it.\n    // Slowly.\n    Open()\n    {\n    }\n\n    // Apart.\n\n    Shut() { }\n}\n")
        self.ask("before", "-p", "Box.dk", "Box.Open()", "    Peek() { }")
        self.ask("before", "-p", "Box.dk", "Box.Shut()", "    Mid() { }")
        self.ask("before", "-p", "Box.dk", "--match", "Open()", "Box.Open()", "    // Wide.")
        self.assertEqual(path.read_bytes(), b"Box\n{\n    Peek() { }\n    // Opens it.\n    // Slowly.\n    // Wide.\n    Open()\n    {\n    }\n\n"
                                            b"    // Apart.\n\n    Mid() { }\n    Shut() { }\n}\n")
        kept = duckq("write", "-p", "Box.dk", "Box.Open()", "    Open() { }", folder=self.folder)
        self.assertIn("the comment above Box.Open() was kept, see lines 4-6", kept.stderr)
        self.assertEqual(duckq("write", "-p", "Box.dk", "Box.Shut()", "    Shut() {  }", folder=self.folder).stderr, "")

    def test_mixed_line_endings(self):
        path = self.folder / "Mixed.dk"
        source = b"a\nb\nc\r\nd\r\ne\r\na\r\nb\r\n"
        for old, new, want in (("a\nb", "x\ny", b"x\ny\nc\r\nd\r\ne\r\nx\r\ny\r\n"), ("b\nc\nd", "x\ny", b"a\nx\ny\r\ne\r\na\r\nb\r\n"),
                               ("\r\nd\r\n", "\n", b"a\nb\nc\r\ne\r\na\r\nb\r\n")):
            path.write_bytes(source)
            self.ask("replace", "--all", path.name, old, new)
            self.assertEqual(path.read_bytes(), want)
        path.write_bytes(source)
        self.ask("after", "Mixed.dk:1", "one")
        self.ask("after", "Mixed.dk:5", "five")
        self.assertEqual(path.read_bytes(), b"a\none\nb\nc\r\nd\r\nfive\r\ne\r\na\r\nb\r\n")

    def test_previews(self):
        path = self.folder / "Long.dk"
        path.write_text("int A = 1\n" + "// far\n" * 300 + "int B = A + A\nint C = A\n")
        self.assertEqual(self.ask("replace", "--all", "--dry-run", path.name, "A", "Z").splitlines()[1:],
                         ["@@ line 1 @@", "-int A = 1", "+int Z = 1", "@@ line 302 @@", "-int B = A + A", "-int C = A", "+int B = Z + Z", "+int C = Z"])
        self.assertEqual(self.ask("replace", "--dry-run", path.name, "A = 1\n// far", "A = 1").splitlines()[1:], ["@@ line 2 @@", "-// far"])
        self.assertEqual(self.ask("after", "--dry-run", "Long.dk:302", "// new").splitlines()[1:], ["@@ line 303 @@", "+// new"])

    def test_ambiguous(self):
        def refusal(*args):
            result = duckq(*args, folder=self.folder)
            self.assertEqual(result.returncode, 2, args)
            return result.stderr

        error = refusal("write", "Spawn()", "x")
        self.assertIn(ITEM + ":17-23  Item* Spawn(int value)", error)
        self.ask("replace", ITEM + ":17-23", "int value", "int amount")  # As the message gives it.
        (self.folder / "Core/Sub").mkdir()
        shutil.copy(self.folder / ITEM, self.folder / "Core/Sub/Item.dk")
        for target in ("Item.dk", "Item.dk:3"):
            error = refusal("replace", target, "a", "b")
            self.assertIn("  Core/Item.dk", error)
            self.assertIn("  Core/Sub/Item.dk", error)
        path = self.folder / "Many.dk"
        path.write_text("    // same\n" * 30)
        for args in (("replace", path.name, "same", "x"), ("before", "--match", "same", path.name, "x")):
            error = refusal(*args)
            self.assertIn("\n  line 1  // same\n  line 2  // same\n", error)
            self.assertIn("and 18 more", error)


class NoProject(unittest.TestCase):
    """Without a .dkp nothing says what belongs together, so only what is named is read."""

    def test_refused(self):
        folder = Path(TEMP.name).resolve() / self._testMethodName
        shutil.copytree(SOURCE, folder / "Game One", ignore=shutil.ignore_patterns(".duck"))
        (folder / "Loose").mkdir()
        (folder / "Loose/Alone.dk").write_text("Alone()\n{\n}\n")
        for args in (["Player"], ["check"], ["uses", "Player"], ["list", "files"], ["-F", "Speed"], ["Alone.dk"], ["Player", "in", "Nowhere"],
                     ["replace", "Player.Update()", "a", "b"], ["replace", "Player.dk:3", "a", "b"], ["serve"], ["serve", "--stop"]):
            result = duckq(*args, folder=folder)
            self.assertEqual((result.returncode, result.stdout), (2, ""), args)
            self.assertIn("there is no Duck project (.dkp file) in ", result.stderr)
            self.assertIn("run duckq there: Game One\n", result.stderr)
        self.assertNotIn("note", duckq("Player", folder=folder / "Loose").stderr)
        self.assertFalse(list(folder.rglob(".duck")))
        # What names a project, a file or a folder still works from outside.
        for args in (["Player.Update()", "in", "Game One/Game"], ["Game One/Game/Player.dk:14"], ["Loose/Alone.dk"], ["-r", "Loose/Alone.dk:1-2"],
                     ["-p", "Loose", "Alone()"], ["-p", "Loose/Alone.dk", "Alone()"], ["-p", "Game One/Query.dkp", "Player.Update()"],
                     ["append", "Loose/Alone.dk", "// end"], ["replace", "Loose/Alone.dk:4", "end", "done"]):
            result = duckq(*args, folder=folder)
            self.assertEqual(result.returncode, 0, (args, result.stderr))
        self.assertFalse((folder / ".duck").exists())


class Unread(unittest.TestCase):
    """A project file that cannot be read is named, and nothing passes as complete."""

    def setUp(self):
        self.folder = Path(TEMP.name).resolve() / self._testMethodName
        (self.folder / "Game").mkdir(parents=True)
        (self.folder / "Game/Player.dk").write_text(
            "Player\n{\n    float Speed = 2.0\n\n    Update()\n    {\n        Speed += 1.0\n    }\n}\n\nMain()\n{\n    Player p\n    p.Update()\n}\n")
        self.good = 'version = 1\n\n[project]\nname = "Game"\nentry = "game"\n\n[modules.game]\nsources = ["Game/**/*.dk"]\n'
        self.other = self.folder / "Other.dkp"
        for project in (self.folder / "Query.dkp", self.other):
            project.write_text(self.good)

    def ask(self, *args, status=2):
        result = duckq(*args, folder=self.folder)
        self.assertEqual(result.returncode, status, (args, result.stderr))
        return result

    def every_way(self):
        self.assertIn("no errors; ", self.ask("check", status=0).stderr)
        for text, reason in ((self.good.replace("[project]", "[projec"), "Other.dkp:3:"),
                             ('include = "Gone.toml"\n' + self.good, "included file not found"),
                             (self.good.replace('"game"', '"gam"'), "entry module 'gam'")):
            self.other.write_text(text)
            for _ in range(2):  # The second time from the index.
                for args in (["check"], ["uses", "Player.Speed"], ["Player.Update()"], ["-F", "Speed"], ["uses", "Nope"]):
                    error = self.ask(*args).stderr
                    self.assertIn("left out, as it cannot be read: Other.dkp:", error)
                    self.assertIn(reason, error)
                self.assertIn("no errors in the projects that were checked", self.ask("check").stderr)
            self.assertTrue(json.loads(self.ask("--json", "Player.Update()").stdout))
        (self.folder / "Gone.toml").write_text("")
        self.other.write_text('include = "Gone.toml"\n' + self.good)
        self.assertNotIn("left out", self.ask("check", status=0).stderr)

    def test_one_of_two(self):
        self.every_way()

    def test_with_server(self):
        with Server(self.folder):
            self.every_way()

    def test_all(self):
        for file in (self.other, self.folder / "Query.dkp"):
            file.write_text("version = 1\n[projec")
        error = self.ask("check").stderr
        self.assertIn("Other.dkp:", error)
        self.assertIn("Query.dkp:", error)

    def test_edits_say_so(self):
        self.other.write_text("version = 1\n[projec")
        self.assertIn("left out", self.ask("replace", "Player.Update()", "Speed +=", "Speed -=", status=0).stderr)

    def test_other_systems(self):
        self.other.write_text(self.good.replace('"Game/**/*.dk"', '"Game/**/*.dk", "Only/{system}/*.dk"'))
        (self.folder / "Only/Web").mkdir(parents=True)
        (self.folder / "Only/Web/Page.dk").write_text("Page()\n{\n}\n")
        self.ask("Page()", status=0)
        self.assertIn("not checked, as it cannot be read for this system: Other.dkp: ", self.ask("check").stderr)
        self.assertNotIn("not checked", self.ask("check", "--target", "wasm64", status=0).stderr)


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0], *rest])
