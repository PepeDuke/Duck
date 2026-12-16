"""Duck's DB namespace: the MySQL-syntax cases, the Duck API and its linking.

Tests/db_sql.cases runs through duck_db_check (Tests/DbCheck.cpp) on an
in-memory SQLite database and on a SQLite file. With DUCK_TEST_POSTGRES set to
a connection string (postgres:///duck_test on a local server) the cases and
the Duck program also run on Postgres; that database's tables are replaced.
"""
import argparse
import os
import subprocess
import tempfile
from pathlib import Path

parser = argparse.ArgumentParser()
parser.add_argument("--compiler", required=True)
parser.add_argument("--clang", required=True)
parser.add_argument("--check", required=True)
args = parser.parse_args()

here = Path(__file__).resolve().parent
postgres = os.environ.get("DUCK_TEST_POSTGRES", "")

# Every Print must print 1. URL is replaced with the connection string, and
# FOLDER with a folder of migrations.
program = r"""
Main()
{
    db :: DB.Open(URL)
    Print(db.IsOpen())
    Print(db.Error() == "")
    db.Execute("DROP TABLE IF EXISTS duck_migrations, players, notes")
    Print(db.Execute("CREATE TABLE players (id BIGINT AUTO_INCREMENT PRIMARY KEY, name VARCHAR(40) NOT NULL UNIQUE, gold INT, seen DATETIME, data BLOB)") == 0)

    add :: db.Prepare("INSERT INTO players (name, gold, seen, data) VALUES (?, ?, ?, ?)")
    Print(add.IsReady())
    byte [3] raw = {1, 2, 255}
    add.AddText("ann")
    add.AddLong(10)
    add.AddDateTime(datetime(2026, 12, 9, 10, 30, 15, 250000000))
    add.AddBytes(&raw[0], 3)
    Print(add.Count() == 4)
    Print(add.Execute() == 1)
    Print(add.Count() == 0)
    add.AddString("bøb")
    add.AddLong(7)
    add.AddNull()
    add.AddNull()
    Print(add.Execute() == 1)

    rows :: db.Query("SELECT id, name, gold, seen, data FROM players ORDER BY id")
    Print(rows.Next())
    Print(rows.Columns() == 5)
    Print(rows.GetLong(0) == 1)
    Print(rows.GetText(1) == "ann")
    Print(rows.GetInt(2) == 10)
    datetime seen = datetime(1, 1, 1, 0, 0, 0)
    Print(rows.GetDateTime(3, seen))
    Print(seen == datetime(2026, 12, 9, 10, 30, 15, 250000000))
    byte [8] back
    Print(rows.GetBytes(4, &back[0], 8) == 3)
    Print(back[0] == (byte)1 && back[2] == (byte)255)
    Print(rows.Next())
    Print(rows.GetString(1) == "bøb")
    Print(rows.IsNull(3) && rows.IsNull(4))
    Print(!rows.GetDateTime(3, seen))
    Print(!rows.Next())
    Print(!rows.Failed())

    Print(db.Execute("INSERT INTO players (name) VALUES ('ann')") == -1)
    Print(db.LastError() == DbError.Duplicate)
    Print(db.ErrorCode() != "")
    Print(db.Execute("SELECT 1 XOR 2") == -1)
    Print(db.LastError() == DbError.Syntax)
    Print(db.ErrorLine() == 1 && db.ErrorColumn() == 10)

    bad :: db.Prepare("UPDATE players SET gold = 1 LIMIT 1")
    Print(!bad.IsReady())
    Print(db.ErrorColumn() == 29)

    // Text parameters and results are UTF-8 both ways.
    find :: db.Prepare("SELECT gold FROM players WHERE name = ?")
    find.AddString("bøb")
    found :: find.Query()
    Print(found.Next() && found.GetLong(0) == 7)
    found = null

    ok : db.Transaction(@ bool()
    {
        return db.Execute("UPDATE players SET gold = gold + 1") == 2
    })
    Print(ok)
    no : db.Transaction(@ bool()
    {
        db.Execute("DELETE FROM players")
        return false
    })
    Print(!no)
    sum :: db.Query("SELECT SUM(gold), COUNT(*) FROM players")
    Print(sum.Next() && sum.GetLong(0) == 19 && sum.GetLong(1) == 2)
    sum = null

    // A failed query has no rows and says why.
    missing :: db.Query("SELECT nothing FROM players")
    Print(!missing.Next())
    Print(missing.Failed() && missing.LastError() == DbError.Syntax)
    missing = null

    // Migrations run once each, in version order.
    Print(db.Migrate(FOLDER))
    Print(db.Migrate(FOLDER))
    notes :: db.Query("SELECT body FROM notes ORDER BY id")
    Print(notes.Next() && notes.GetText(0) == "first")
    Print(notes.Next() && notes.GetText(0) == "second")
    Print(!notes.Next())
    notes = null
    versions :: db.Query("SELECT COUNT(*) FROM duck_migrations")
    Print(versions.Next() && versions.GetLong(0) == 2)
    versions = null

    // A statement outlives its connection's Close and then fails cleanly.
    db.Close()
    Print(!db.IsOpen())
    find.AddString("ann")
    late :: find.Query()
    Print(!late.Next() && late.LastError() == DbError.Connection)

    nowhere :: DB.Open("mysql://localhost")
    Print(!nowhere.IsOpen() && nowhere.LastError() == DbError.Connection)
}
"""
CHECKS = program.count("    Print(")


def run(*command, success=True, cwd=None, env=None):
    result = subprocess.run(command, cwd=cwd, capture_output=True, text=True, timeout=300, env=env)
    if (result.returncode == 0) != success:
        raise RuntimeError(f"{command}: {result.stdout}{result.stderr}")
    return result


def duck_string(text):
    return '"' + text.replace("\\", "/") + '"'


with tempfile.TemporaryDirectory(prefix="duck db ") as directory:
    root = Path(directory)

    # The MySQL cases, through the runtime's C ABI.
    cases = str(here / "db_sql.cases")
    targets = ["sqlite::memory:", "sqlite:" + str(root / "cases.db")]
    if postgres:
        targets.append(postgres)
    for target in targets:
        result = subprocess.run([args.check, cases, target], capture_output=True, text=True, timeout=300)
        assert result.returncode == 0, f"{target}:\n{result.stdout}{result.stderr}"
        print(result.stdout.strip().splitlines()[-1])

    # The Duck API.
    migrations = root / "Schema"
    migrations.mkdir()
    (migrations / "002_more.sql").write_text("INSERT INTO notes (body) VALUES ('second');\n", encoding="utf-8")
    (migrations / "001_notes.sql").write_text(
        "CREATE TABLE notes (id INT AUTO_INCREMENT PRIMARY KEY, body TEXT NOT NULL);\n"
        "INSERT INTO notes (body) VALUES ('first');\n", encoding="utf-8")
    (migrations / "readme.txt").write_text("not a migration", encoding="utf-8")
    urls = ["sqlite:" + str(root / "api.db").replace("\\", "/")]
    if postgres:
        urls.append(postgres)
    for i, url in enumerate(urls):
        source = program.replace("URL", duck_string(url)).replace("FOLDER", duck_string(str(migrations)))
        (root / f"db{i}.dk").write_text(source, encoding="utf-8")
        run(args.compiler, f"db{i}.dk", "-o", f"db{i}.ll", cwd=directory)
        run(args.clang, "-Wno-override-module", f"db{i}.ll", *([] if os.name == "nt" else ["-fuse-ld=lld"]), "-o",
            f"db{i}.exe", cwd=directory)
        result = run(str(root / f"db{i}.exe"), cwd=directory)
        lines = result.stdout.splitlines()
        failed = [n + 1 for n, line in enumerate(lines) if line != "1"]
        assert len(lines) == CHECKS and not failed, f"{url}: checks {failed} of {CHECKS} failed:\n{result.stdout}"

    # SQL"..." literals are checked at compile time, on every database, and
    # may span lines; a variable may still be called SQL.
    checked = (
        "Main()\n{\n    int SQL = 4\n    Print(SQL == 4)\n    db :: DB.Open(\"sqlite::memory:\")\n"
        "    Print(db.Execute(SQL\"CREATE TABLE t (\n        id INT AUTO_INCREMENT PRIMARY KEY,\n"
        "        name VARCHAR(9) NOT NULL UNIQUE)\") == 0)\n"
        "    add :: db.Prepare(SQL\"INSERT INTO t (name) VALUES (?) ON DUPLICATE KEY UPDATE name = VALUES(name)\")\n"
        "    add.AddText(\"a_b\")\n    Print(add.Execute() == 1)\n"
        "    rows :: db.Query(SQL\"SELECT name FROM t WHERE name LIKE 'a\\\\_%' AND name <> \\\"x\\\"\")\n"
        "    Print(rows.Next() && rows.GetText(0) == \"a_b\")\n}\n")
    (root / "checked.dk").write_text(checked, encoding="utf-8")
    run(args.compiler, "checked.dk", "-o", "checked.ll", cwd=directory)
    run(args.clang, "-Wno-override-module", "checked.ll", *([] if os.name == "nt" else ["-fuse-ld=lld"]), "-o",
        "checked.exe", cwd=directory)
    lines = run(str(root / "checked.exe"), cwd=directory).stdout.splitlines()
    assert lines == ["1"] * 4, lines

    refused = [
        ('db.Execute(SQL"UPDATE t SET name = 1 WHERE id = 1 LIMIT 1")', "4:55", "UPDATE and DELETE cannot use LIMIT"),
        ('db.Execute(SQL"SELECT id\n        FROM t\n        WHERE a XOR b")', "6:17", "XOR is not supported"),
        # The column counts source bytes, so the escape before it is two.
        ('db.Execute(SQL"SELECT \'\\t\' REGEXP 1")', "4:32", "REGEXP is not supported"),
        ('db.Execute(SQL"SELECT nope(1)")', "4:27", "unknown function nope"),
        ('db.Execute(SQL"SELECT 1', "4:19", "unterminated SQL literal"),
    ]
    for body, place, message in refused:
        (root / "bad.dk").write_text("Main()\n{\n    db :: DB.Open(\"sqlite::memory:\")\n    " + body + "\n}\n",
                                     encoding="utf-8")
        error = run(args.compiler, "bad.dk", "-o", "bad.ll", success=False, cwd=directory).stderr
        assert f"bad.dk:{place}: error:" in error and message in error, f"{body}:\n{error}"

    # Only programs that use DB link it.
    (root / "plain.dk").write_text("Main()\n{\n    Print(1)\n}\n", encoding="utf-8")
    run(args.compiler, "plain.dk", "-o", "plain.ll", cwd=directory)
    assert "DB runtime" not in (root / "plain.ll").read_text(encoding="utf-8")
    assert "DB runtime" in (root / "db0.ll").read_text(encoding="utf-8")

    # A program's own DB is not the standard one.
    (root / "own.dk").write_text("DB\n#{\n    int Seven() { return 7 }\n}\nMain()\n{\n    Print(DB.Seven())\n}\n", encoding="utf-8")
    run(args.compiler, "own.dk", "-o", "own.ll", cwd=directory)
    assert "DB runtime" not in (root / "own.ll").read_text(encoding="utf-8")

    error = run(args.compiler, "--target", "wasm64", "db0.dk", "-o", "web.ll", success=False, cwd=directory).stderr
    assert "DB is not available for wasm64" in error, error
    other = "linux" if os.name == "nt" else "windows"
    error = run(args.compiler, "--target", other, "db0.dk", "-o", "other.ll", success=False, cwd=directory).stderr
    assert "--runtime db=" in error, error

where = "SQLite" + (" and Postgres" if postgres else " (set DUCK_TEST_POSTGRES for Postgres)")
print(f"DB: cases, {CHECKS} API checks and SQL\"...\" literal checks passed on {where}")
