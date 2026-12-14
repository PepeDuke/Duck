"""duckq: every query shape against the QueryFixture project."""
import argparse
from pathlib import Path
import subprocess
import sys
import unittest

# Tests/json.py would shadow the standard json module.
sys.path = [p for p in sys.path if Path(p or ".").resolve() != Path(__file__).resolve().parent]
import json  # noqa: E402

parser = argparse.ArgumentParser()
parser.add_argument("--query", required=True)
options, rest = parser.parse_known_args()
options.query = str(Path(options.query).resolve())

FIXTURE = Path(__file__).resolve().parent / "QueryFixture"
ITEM, PLAYER, MORE = "Core/Item.dk", "Game/Player.dk", "Game/PlayerMore.dk"


def duckq(*args):
    return subprocess.run([options.query, *args], cwd=FIXTURE, capture_output=True, text=True,
                          encoding="utf-8", timeout=60)


def found(*args):
    """The (file, line) of each result, from --json."""
    result = duckq("--json", *args)
    if result.returncode not in (0, 1):
        raise AssertionError(result.stderr)
    return [(hit["file"], hit["line"]) for hit in json.loads(result.stdout)]


class Shapes(unittest.TestCase):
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


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0], *rest])
