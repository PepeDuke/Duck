"""Tests Duck's Json namespace: the parser, values read through [], and the
writer. One Duck program runs every check and prints how many failed."""
import argparse
import os
import subprocess
import tempfile
from pathlib import Path

PROGRAM = r'''
Checks
#{
    int Failed = 0
    int Passed = 0

    Expect(bool ok, name label)
    {
        if ok
            Passed++
        else
        {
            Failed++
            Print("FAILED: " + label)
        }
    }

    // A parse that must fail, at line:column, with a message holding `part`.
    Refuse(name text, int line, int column, name label)
    {
        bad :: Json.Parse(text)
        ok : bad.Failed() && bad.ErrorLine() == line && bad.ErrorColumn() == column && !bad.Root().Exists()
        if !ok
        {
            Print(bad.Error())
            Print(bad.ErrorLine())
            Print(bad.ErrorColumn())
        }
        Expect(ok, label)
    }
}

Main()
{
    name source = "{\"player\": {\"name\": \"Ann\", \"gold\": 1500, \"ratio\": 0.25, \"alive\": true, "
    source = source + "\"items\": [{\"id\": 7}, {\"id\": 9, \"tags\": [\"a\", \"b\"]}], \"guild\": null}, "
    source = source + "\"motd\": \"caf\\u00e9 \\ud83d\\ude00 \\\"q\\\" \\\\ \\/ \\n\", \"big\": 9223372036854775807, "
    source = source + "\"low\": -9223372036854775808, \"huge\": 9223372036854775808, \"half\": 2.5, \"whole\": 3.0, "
    source = source + "\"exp\": 1e3, \"dup\": 1, \"dup\": 2}"
    doc :: Json.Parse(source)
    Checks.Expect(!doc.Failed(), "parses")
    Checks.Expect(doc.Error() == "", "no error")

    player : doc["player"]
    Checks.Expect(player.Kind() == JsonKind.Object, "object kind")
    Checks.Expect(player["name"].Name() == "Ann", "name")
    Checks.Expect(player["name"].String() == (string)"Ann", "string")
    Checks.Expect(player["gold"].Long() == 1500, "long")
    Checks.Expect(player["gold"].Int() == 1500, "int")
    Checks.Expect(player["ratio"].Double() (0.0)== 0.25, "double")
    Checks.Expect(player["alive"].Bool(), "bool")
    Checks.Expect(player["guild"].IsNull() && player["guild"].Exists(), "null exists")
    Checks.Expect(player.Has("guild") && !player.Has("clan"), "has")
    Checks.Expect(player.Count() == 6, "object count")
    Checks.Expect(player.KeyAt(0) == "name" && player.KeyAt(5) == "guild", "keys in order")
    Checks.Expect(player.KeyAt(6) == "", "key past the end")
    Checks.Expect(player[1].Long() == 1500, "object member by position")

    items : player["items"]
    Checks.Expect(items.Kind() == JsonKind.Array && items.Count() == 2, "array")
    Checks.Expect(items[0]["id"].Long() == 7 && items[1]["id"].Long() == 9, "array elements")
    Checks.Expect(doc["player"]["items"][1]["tags"][1].Name() == "b", "deep chain")
    int sum = 0
    for i : 0; i < items.Count(); i++
        sum += items[i]["id"].Int()
    Checks.Expect(sum == 16, "loop over an array")

    // Missing values and wrong kinds read as defaults; nothing traps.
    Checks.Expect(!player["clan"].Exists() && player["clan"].Kind() == JsonKind.Missing, "missing")
    Checks.Expect(player["clan"]["x"][3].Long() == 0, "missing chain")
    Checks.Expect(items[2].Kind() == JsonKind.Missing && items[-1].Kind() == JsonKind.Missing, "index out of range")
    Checks.Expect(player["name"].Long() == 0 && player["gold"].Name() == "" && player["gold"].Bool() == false, "wrong kinds")
    Checks.Expect(items["id"].Exists() == false && player[0]["x"].Exists() == false, "key on an array")
    Checks.Expect(player["gold"].Count() == 0, "count of a number")

    // Numbers.
    Checks.Expect(doc["big"].Long() == long.Max && doc["low"].Long() == long.Min, "int64 range")
    Checks.Expect(doc["huge"].Long() == 0 && doc["huge"].Double() > 9.0e18, "beyond int64")
    Checks.Expect(doc["half"].Long() == 0 && doc["whole"].Long() == 3 && doc["exp"].Long() == 1000, "whole numbers")
    Checks.Expect(doc["big"].Int() == 0, "int range")

    // Escapes and UTF-8.
    Checks.Expect(doc["motd"].Name() == "café 😀 \"q\" \\ / \n", "escapes")
    Checks.Expect(doc["dup"].Long() == 2, "a repeated key: the last wins")

    // A value outliving its document reads as missing.
    JsonValue kept()
    {
        inner :: Json.Parse("{\"a\": 5}")
        kept = inner["a"]
        Checks.Expect(kept.Long() == 5, "value while alive")
    }
    Checks.Expect(kept.Kind() == JsonKind.Missing && kept.Long() == 0, "value after its document")

    // Other top-level values.
    number :: Json.Parse(" 42 ")
    Checks.Expect(number.Root().Long() == 42, "top-level number")
    list :: Json.Parse("[1,[2,[3]]]")
    Checks.Expect(list[1][1][0].Long() == 3, "document index")
    empty :: Json.Parse("{}")
    Checks.Expect(!empty.Failed() && empty.Root().Count() == 0, "empty object")

    // Refusals, at the place the text stops being JSON.
    Checks.Refuse("{\"a\": 1,}", 1, 9, "trailing comma")
    Checks.Refuse("[1, 2,]", 1, 7, "trailing comma in an array")
    Checks.Refuse("{\"a\":\n  01}", 2, 4, "leading zero")
    Checks.Refuse("{\"a\": \"\\x\"}", 1, 8, "unknown escape")
    Checks.Refuse("{\"a\": \"line\nbreak\"}", 1, 12, "raw line break in a string")
    Checks.Refuse("{\"a\": 1} x", 1, 10, "text after the value")
    Checks.Refuse("", 1, 1, "empty text")
    Checks.Refuse("{a: 1}", 1, 2, "unquoted key")
    Checks.Refuse("[tru]", 1, 2, "misspelled literal")
    Checks.Refuse("{\"a\": 1 \"b\": 2}", 1, 9, "missing comma")
    Checks.Refuse("\"\\ud83d\"", 1, 8, "lone surrogate")
    Checks.Refuse("[\"é\", ]", 1, 7, "columns count characters")
    deep :: Json.Parse(Deep(600))
    Checks.Expect(deep.Failed() && deep.Error() == "nested more than 512 deep", "depth limit")
    fine :: Json.Parse(Deep(500))
    Checks.Expect(!fine.Failed(), "deep but fine")

    // The writer.
    JsonWriter w
    w.Object()
    w.Key("player")
    w.Name("A\"nn\n\t")
    w.Key("gold")
    w.Long(-5)
    w.Key("ratio")
    w.Double(0.1)
    w.Key("tiny")
    w.Double(1.0e-300)
    w.Key("ok")
    w.Bool(true)
    w.Key("none")
    w.Null()
    w.Key("list")
    w.Array()
    w.Int(1)
    w.String((string)"two")
    w.Array()
    w.End()
    w.End()
    w.End()
    Checks.Expect(!w.Failed(), "writer ok")
    written : w.Result()
    Checks.Expect(written == "{\"player\":\"A\\\"nn\\n\\t\",\"gold\":-5,\"ratio\":0.1,\"tiny\":1e-300,\"ok\":true,\"none\":null,\"list\":[1,\"two\",[]]}", "written text")
    back :: Json.Parse(written)
    double tenth = 0.1
    Checks.Expect(back["player"].Name() == "A\"nn\n\t" && back["ratio"].Double() (0.0)== tenth, "round trip")

    // Mistakes make the writer fail, and Result gives nothing.
    JsonWriter noKey
    noKey.Object()
    noKey.Long(1)
    noKey.End()
    Checks.Expect(noKey.Failed() && noKey.Result() == "" && noKey.Error() == "a value in an object needs a Key first", "value without a key")
    JsonWriter open
    open.Array()
    open.Long(1)
    Checks.Expect(open.Failed() && open.Result() == "" && open.Error() == "the JSON is not complete", "missing End")
    JsonWriter extra
    extra.Long(1)
    extra.End()
    Checks.Expect(extra.Failed() && extra.Error() == "End has no Object or Array to close", "End with nothing open")
    JsonWriter keyInArray
    keyInArray.Array()
    keyInArray.Key("x")
    Checks.Expect(keyInArray.Error() == "a Key belongs in an Object", "key in an array")
    JsonWriter two
    two.Long(1)
    two.Long(2)
    Checks.Expect(two.Error() == "the JSON already holds a complete value", "two values")
    two.Clear()
    two.Long(3)
    Checks.Expect(!two.Failed() && two.Result() == "3", "clear starts over")
    JsonWriter control
    control.Name("a\u0001")
    Checks.Expect(control.Result() == "\"a\\u0001\"", "control characters escaped")

    Print(Checks.Passed)
    Print(Checks.Failed)
}

name Deep(int levels)
{
    name text = ""
    for i : 1...levels
        text = text + "["
    for i : 1...levels
        text = text + "]"
    return text
}
'''


def run(*command, cwd=None, success=True):
    result = subprocess.run(command, cwd=cwd, capture_output=True, text=True, encoding="utf-8", errors="replace",
                            timeout=300)
    if success and result.returncode != 0:
        raise RuntimeError(f"{command}: {result.stdout}{result.stderr}")
    return result


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--compiler", required=True)
    parser.add_argument("--clang", required=True)
    # With these the same checks also run as a wasm64 program, in Node.
    parser.add_argument("--builder")
    parser.add_argument("--emcc")
    parser.add_argument("--node")
    args = parser.parse_args()
    link = [] if os.name == "nt" else ["-fuse-ld=lld"]

    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        (root / "json.dk").write_text(PROGRAM, encoding="utf-8")
        run(args.compiler, "json.dk", "-o", "json.ll", cwd=directory)
        run(args.clang, "-Wno-override-module", "json.ll", *link, "-o", "json.exe", cwd=directory)
        result = run(str(root / "json.exe"), cwd=directory, success=False)
        lines = result.stdout.splitlines()
        if result.returncode != 0 or not lines or lines[-1] != "0":
            raise SystemExit(f"Json checks failed (exit {result.returncode}):\n{result.stdout}{result.stderr}")
        print(f"Json: {lines[-2]} checks passed")

        if args.builder and args.emcc and args.node:
            (root / "JsonWeb.dkp").write_text('version = 1\n[project]\nname = "JsonWeb"\nentry = "app"\n'
                                              '[modules.app]\nsources = ["json.dk"]\n')
            run(args.builder, "build", "JsonWeb.dkp", "--compiler", args.compiler, "--target", "wasm64",
                "--emcc", args.emcc, cwd=directory)
            web = run(args.node, str(root / ".duck/build/wasm64/debug/JsonWeb.js"), cwd=directory, success=False)
            if web.returncode != 0 or web.stdout != result.stdout:
                raise SystemExit(f"wasm64 Json differs (exit {web.returncode}):\n{web.stdout}{web.stderr}")
            print(f"Json wasm64: {lines[-2]} checks passed")

        # Only programs that use Json link it, and a container of the user's
        # own called Json stays theirs.
        (root / "plain.dk").write_text("Main()\n{\n    Print(1)\n}\n", encoding="utf-8")
        run(args.compiler, "plain.dk", "-o", "plain.ll", cwd=directory)
        assert "Json runtime" not in (root / "plain.ll").read_text(encoding="utf-8")
        (root / "own.dk").write_text("Json\n#{\n    int Parse()\n    {\n        return 7\n    }\n}\n\n"
                                     "Main()\n{\n    Print(Json.Parse())\n}\n", encoding="utf-8")
        run(args.compiler, "own.dk", "-o", "own.ll", cwd=directory)
        assert "Json runtime" not in (root / "own.ll").read_text(encoding="utf-8")


if __name__ == "__main__":
    main()
