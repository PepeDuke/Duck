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
        self.assertNotIn("note:", duckq("_.Spawn(1)", "in", "Player").stderr)
        self.assertNotIn("note:", duckq("Spawn(...)").stderr)
        self.assertNotIn("note:", duckq("_.Get(...)").stderr)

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
