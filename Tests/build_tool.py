"""Build-tool validation and end-to-end module/link tests."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

parser = argparse.ArgumentParser()
parser.add_argument("--builder", required=True)
parser.add_argument("--compiler", required=True)
parser.add_argument("--clang", required=True)
options, rest = parser.parse_known_args()

BASE = '''version = 1
[project]
name = "Demo"
entry = "app"
[modules.core]
sources = ["core.dk"]
[modules.app]
sources = ["app.dk"]
depends = ["core"]
[modules.extra]
sources = ["extra.dk"]
depends = ["core"]
enabled = false
'''


class Projects(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="duck project & ")
        self.root = Path(self.temp.name)
        self.project = self.root / "demo.dkp"
        self.project.write_text(BASE, encoding="utf-8")
        (self.root / "core.dk").write_text("int Add(int a, int b) { return a + b }", encoding="utf-8")
        (self.root / "app.dk").write_text("Main() { Print(Add(20, 22)) }", encoding="utf-8")
        (self.root / "extra.dk").write_text("int Extra() { return Add(1, 2) }", encoding="utf-8")
        self.addCleanup(self.temp.cleanup)

    def write(self, text):
        self.project.write_text(text, encoding="utf-8")

    def invoke(self, *args, success=True):
        result = subprocess.run([options.builder, "build",
                                 str(self.project), "--compiler", options.compiler, "--clang", options.clang, *args],
                                capture_output=True, text=True, timeout=60)
        if success:
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        else:
            self.assertNotEqual(result.returncode, 0, result.stdout)
        return result

    def test_library_project_reference(self):
        engine = self.root / "separate engine"
        engine.mkdir()
        (engine / "core.dk").write_text("int Add(int a, int b) { return a + b }", encoding="utf-8")
        library = engine / "Engine.dkp"
        library.write_text('version = 1\n[project]\nname = "Engine"\nkind = "library"\n'
                           '[modules.core]\nsources = ["core.dk"]\n', encoding="utf-8")
        self.write('version = 1\nreferences = ["separate engine/Engine.dkp"]\n'
                   '[project]\nname = "Demo"\nentry = "app"\n'
                   '[modules.app]\nsources = ["app.dk"]\ndepends = ["core"]\n')
        self.invoke()
        output = self.root / ".duck/build/debug"
        exe = output / ("Demo.exe" if os.name == "nt" else "Demo")
        self.assertEqual(subprocess.check_output([str(exe)], text=True).strip(), "42")
        self.assertTrue((output / "core.o").exists())
        self.assertTrue((output / "app.o").exists())
        self.project = library
        self.invoke()
        self.assertTrue((engine / ".duck/build/debug/core.o").exists())
        self.assertFalse((engine / ".duck/build/debug/Engine.exe").exists())
        library.write_text(library.read_text().replace('version = 1',
                           'version = 1\nreferences = ["Engine.dkp"]'), encoding="utf-8")
        self.assertIn("project reference cycle", self.invoke(success=False).stderr)

    def test_reference_rejects_executable_and_duplicate_modules(self):
        other = self.root / "other.dkp"
        other.write_text(BASE, encoding="utf-8")
        self.write(BASE.replace('version = 1', 'version = 1\nreferences = ["other.dkp"]'))
        self.assertIn("must be a library", self.invoke(success=False).stderr)
        other.write_text(BASE.replace('entry = "app"', 'kind = "library"'), encoding="utf-8")
        self.assertIn("duplicate module", self.invoke(success=False).stderr)

    def test_library_manifest_validation(self):
        self.write(BASE.replace('entry = "app"', 'kind = "unknown"'))
        self.assertIn("project.kind", self.invoke(success=False).stderr)
        self.write(BASE.replace('entry = "app"', 'kind = "library"\nentry = "app"'))
        self.assertIn("cannot have an entry", self.invoke(success=False).stderr)
        self.write(BASE.replace('entry = "app"', 'kind = "library"'))
        self.assertIn("Main", self.invoke(success=False).stderr)

    def test_graph_and_overrides(self):
        self.invoke()
        output = self.root / ".duck/build/debug"
        self.assertTrue((output / "core.o").exists())
        self.assertTrue((output / "app.o").exists())
        self.assertFalse((output / "extra.o").exists())
        self.invoke("--enable", "extra")
        self.assertTrue((output / "extra.o").exists())
        self.invoke("--enable", "extra", "--module", "extra", "--profile", "release")
        self.assertFalse((self.root / ".duck/build/release/app.o").exists())
        self.assertEqual(self.project.read_text(), BASE)

    def test_invalid_graphs(self):
        cases = [
            (BASE.replace('depends = ["core"]', 'depends = ["missing"]', 1), "missing module"),
            (BASE.replace('[modules.core]', '[modules.core]\ndepends = ["extra"]'), "cycle"),
            (BASE.replace('[modules.core]', '[modules.core]\nenabled = false'), "disabled"),
            (BASE.replace('[modules.core]', '[modules.core]\ndepends = ["app"]'), "entry module"),
            (BASE.replace('sources = ["core.dk"]', 'sources = ["absent*.dk"]'), "matches no files"),
            (BASE.replace('sources = ["app.dk"]', 'sources = ["core.dk"]'), "belongs to both"),
            (BASE.replace('enabled = false', 'enabled = "false"'), "must be true or false"),
            (BASE.replace('entry = "app"', 'entry = "unknown"'), "does not exist"),
            (BASE.replace('version = 1', 'version = true'), "version = 1"),
            (BASE.replace('[modules.core]', '[modules.core]\ndepnds = []'), "unknown keys"),
        ]
        for text, error in cases:
            with self.subTest(error=error):
                self.write(text)
                self.assertIn(error, self.invoke(success=False).stderr)

    def test_bad_overrides(self):
        self.assertIn("both enabled and disabled", self.invoke("--enable", "extra", "--disable", "extra", success=False).stderr)
        self.assertIn("unknown module", self.invoke("--enable", "missing", success=False).stderr)
        self.assertIn("entry module cannot be disabled", self.invoke("--disable", "app", success=False).stderr)

    def test_manifest_validation(self):
        cases = [
            (BASE.replace('version = 1', 'version = 1.0'), "version = 1"),
            (BASE.replace('name = "Demo"', 'name = "CON"'), "reserved filename"),
            (BASE.replace('sources = ["core.dk"]', 'sources = []'), "cannot be empty"),
            (BASE.replace('sources = ["core.dk"]', 'sources = ["core.dk", "core.dk"]'), "duplicates"),
            (BASE.replace('sources = ["core.dk"]', 'sources = [1]'), "string"),
            (BASE.replace('sources = ["core.dk"]', 'sources = ["demo.dkp"]'), "not a .dk file"),
            (BASE + '\n[toolchain]\ncompiler = false\n', "nonempty string"),
            (BASE + '\n[link]\nlibraries = ["-bad"]\n', "must not be linker options"),
            (BASE + '\n[link]\nlibrary_paths = ["missing"]\n', "library directory not found"),
            (BASE + '\n[link]\nlibraries = ["x", "x"]\n', "duplicates"),
            (BASE + '\n[link]\nunknown = []\n', "unknown keys"),
            (BASE + '\n[link\n', "Error"),
        ]
        for text, error in cases:
            with self.subTest(error=error):
                self.write(text)
                self.assertIn(error, self.invoke(success=False).stderr)

    def test_recursive_globs_and_toml(self):
        # Exercise actual TOML syntax, zero-depth **, nested files, character
        # classes, overlapping patterns, and exclusion of hidden directories.
        directory = self.root / "src"
        (directory / "nested").mkdir(parents=True)
        (directory / ".hidden").mkdir()
        (self.root / "core.dk").rename(directory / "core.dk")
        (directory / "nested/helper.dk").write_text("int Helper() { return 1 }", encoding="utf-8")
        (directory / ".hidden/bad.dk").write_text("invalid code", encoding="utf-8")
        self.write(BASE.replace('version = 1', 'version = 0x1').replace(
            'sources = ["core.dk"]', "sources = [\n  'src/**/*.dk', # recursive\n  'src/[c]ore.?k',\n]"))
        self.invoke()
        ir = (self.root / ".duck/build/debug/core.ll").read_text()
        self.assertIn("define i32 @duck.Helper", ir)
        self.assertEqual(ir.count("define i32 @duck.Add"), 1)

    def test_disabled_sources_are_not_required(self):
        (self.root / "extra.dk").unlink()
        self.invoke("--module", "core")
        self.assertIn("matches no files", self.invoke("--enable", "extra", success=False).stderr)

    def test_invalid_cli(self):
        for args, error in [(("--module", "missing"), "unknown module"),
                            (("--profile", "fast"), "unknown profile"),
                            (("--unknown",), "unknown option"),
                            (("--module",), "missing value")]:
            with self.subTest(args=args):
                self.assertIn(error, self.invoke(*args, success=False).stderr)

    FLAGS = '''[defines]
CHEATS = false
LEVEL = 1
HOST = "local host"
[defines.debug]
CHEATS = true
LEVEL = -3
[defines.playtest]
CHEATS = true
'''

    def flag_program(self):
        self.write(BASE + self.FLAGS)
        (self.root / "app.dk").write_text(
            "#if CHEATS\n{\nint Cheats() { return 1 }\n}\n#else\n{\nint Cheats() { return 0 }\n}\n"
            "Main() {\nPrint(Cheats())\nPrint(CoreLevel())\n"
            '#if HOST == "local host"\n{\nPrint("local")\n}\n#else\n{\nPrint("remote")\n}\n}', encoding="utf-8")
        (self.root / "core.dk").write_text(
            "#if LEVEL < 0\n{\nint CoreLevel() { return 3 }\n}\n#else\n{\n#if LEVEL == 1\n{\n"
            "int CoreLevel() { return 1 }\n}\n#else\n{\nint CoreLevel() { return 9 }\n}\n}", encoding="utf-8")

    def flag_output(self, *args, profile="debug"):
        self.invoke("--profile", profile, *args)
        exe = self.root / ".duck/build" / profile / ("Demo.exe" if os.name == "nt" else "Demo")
        return subprocess.check_output([str(exe)], text=True).split()

    def test_flags_follow_the_profile(self):
        self.flag_program()
        self.assertEqual(self.flag_output(), ["1", "3", "local"])
        self.assertEqual(self.flag_output(profile="release"), ["0", "1", "local"])
        self.assertEqual(self.flag_output(profile="playtest"), ["1", "1", "local"])
        self.assertIn("-O2", self.invoke("--profile", "playtest", "--define", "LEVEL=2", "--verbose").stdout)

    def test_changed_flags_rebuild(self):
        self.flag_program()
        self.assertEqual(self.flag_output(), ["1", "3", "local"])
        self.assertEqual(self.flag_output("--define", "CHEATS=false", "--define=LEVEL=2", "--define", 'HOST=a "b" \\'),
                         ["0", "9", "remote"])
        self.assertEqual(self.flag_output(), ["1", "3", "local"])
        self.write(BASE + self.FLAGS.replace("LEVEL = -3", "LEVEL = 5"))
        self.assertEqual(self.flag_output(), ["1", "9", "local"])

    def test_included_flags(self):
        self.flag_program()
        (self.root / "demo.flags.toml").write_text(self.FLAGS, encoding="utf-8")
        shared = BASE.replace("version = 1", 'version = 1\ninclude = "demo.flags.toml"')
        self.write(shared)
        self.assertEqual(self.flag_output(), ["1", "3", "local"])
        self.write(shared + "[defines.release]\nLEVEL = 4\n")
        self.assertEqual(self.flag_output(profile="release"), ["0", "9", "local"])
        self.write(shared + "[defines]\nCHEATS = true\n")
        self.assertIn("set twice", self.invoke(success=False).stderr)
        self.write(shared.replace("demo.flags", "missing"))
        self.assertIn("included file not found", self.invoke(success=False).stderr)
        (self.root / "demo.flags.toml").write_text("version = 1\n", encoding="utf-8")
        self.write(shared)
        self.assertIn("unknown keys", self.invoke(success=False).stderr)

    def test_invalid_flags(self):
        cases = [
            ("[defines]\nA = 1.5", "must be true, false, an integer or text"),
            ("[defines]\nA-B = true", "letters, digits and _"),
            ("[defines]\ntrue = true", "must start with a letter"),
            ("[defines]\nA = true\n[defines.debug]\nB = true", "no default; add B to [defines]"),
            ("[defines]\nA = true\n[defines.release]\nA = 1", "must be true or false"),
            ("[defines.Debug]", "only in case"),
        ]
        for text, error in cases:
            with self.subTest(text=text):
                self.write(BASE + text)
                self.assertIn(error, self.invoke(success=False).stderr)
        self.write(BASE + self.FLAGS)
        for args, error in [
            (("--profile", "playtset"), "unknown profile 'playtset' (debug, playtest, release)"),
            (("--define", "CHEETS=true"), "no such flag in [defines]; it has CHEATS, HOST, LEVEL"),
            (("--define", "CHEATS"), "requires NAME=VALUE"),
            (("--define", "CHEATS=1"), "must be true or false, not '1'"),
            (("--define", "LEVEL=two"), "must be an integer"),
            (("--define", "LEVEL=1", "--define", "LEVEL=2"), "given twice"),
        ]:
            with self.subTest(args=args):
                self.assertIn(error, self.invoke(*args, success=False).stderr)
        (self.root / "app.dk").write_text("#define CHEATS true\nMain() { }", encoding="utf-8")
        self.assertIn("already defined for the whole project", self.invoke(success=False).stderr)

    def test_flags_stay_in_their_project(self):
        engine = self.root / "engine"
        engine.mkdir()
        # Both projects use the name FLAG, and only the engine's changes in release.
        (engine / "core.dk").write_text(
            "#if FLAG == 1\n{\nint Engine() { return 1 }\n}\n#else\n{\nint Engine() { return 2 }\n"
            "int OnlyTwo() { return 2 }\n}", encoding="utf-8")
        library = engine / "Engine.dkp"
        flags = '[defines]\nFLAG = 2\n[defines.debug]\nFLAG = 1\n'
        library.write_text('version = 1\n[project]\nname = "Engine"\nkind = "library"\n'
                           '[modules.core]\nsources = ["core.dk"]\n' + flags, encoding="utf-8")
        (self.root / "app.dk").write_text("#if FLAG\n{\nMain() { Print(Engine()) }\n}", encoding="utf-8")
        self.write('version = 1\nreferences = ["engine/Engine.dkp"]\n[project]\nname = "Demo"\nentry = "app"\n'
                   '[modules.app]\nsources = ["app.dk"]\ndepends = ["core"]\n'
                   '[defines]\nFLAG = true\n[defines.mine]\n')
        for _ in range(2):  # From the engine's sources, then from its interface.
            self.assertEqual(self.flag_output(), ["1"])
            (self.root / "app.dk").write_text("#if FLAG\n{\nMain() { Print(Engine() + 0) }\n}", encoding="utf-8")
        # A profile the engine lacks leaves its defaults.
        self.assertEqual(self.flag_output(profile="mine"), ["2"])

    def test_flags_reach_duck_test(self):
        self.write(BASE + self.FLAGS)
        (self.root / "app.dk").write_text(
            "Main() { }\nApp\n{\nint One() { return 1 }\n}\nT{\n#if CHEATS\n{\nWithCheats() { T.IsTrue(true) }\n}\n"
            "#else\n{\nWithout() { T.IsTrue(true) }\n}\n}", encoding="utf-8")
        self.assertIn("App.WithCheats", self.duck_test("--list"))
        self.assertIn("App.Without", self.duck_test("--list", "--define", "CHEATS=false"))
        self.assertIn("App.Without", self.duck_test("--list", "--profile", "release"))

    def test_compiler_defines(self):
        source, output = self.root / "one.dk", self.root / "one.ll"
        source.write_text("Main()\n{\n#if CHEATS && LEVEL > 2\n{\nPrint(\"on\")\n}\n}", encoding="utf-8")

        def compile(*args):
            return subprocess.run([options.compiler, str(source), *args, "-o", str(output)], capture_output=True, text=True, timeout=60)
        self.assertEqual(compile("--define", "CHEATS=true", "--define", "LEVEL=3").returncode, 0)
        for args, error in [((), "'CHEATS' is not defined here"), (("--define", "CHEATS"), "expected NAME=VALUE"),
                            (("--define", "CHEATS=yes"), "the value must be true, false"),
                            (("--define", "1=true"), "must be an identifier"),
                            (("--define", "A=1", "--define", "A=2"), "given twice")]:
            with self.subTest(args=args):
                result = compile(*args)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(error, result.stderr)

    def test_separate_objects_and_optional_module(self):
        self.invoke("--enable", "extra")
        output = self.root / ".duck/build/debug"
        for module in ("core", "app", "extra"):
            self.assertTrue((output / (module + ".o")).is_file())
        app_ir = (output / "app.ll").read_text()
        self.assertIn("declare i32 @duck.Add", app_ir)
        self.assertNotIn("define i32 @duck.Add", app_ir)
        self.assertNotIn("@main", (output / "core.ll").read_text())
        exe = output / ("Demo.exe" if os.name == "nt" else "Demo")
        self.assertEqual(subprocess.check_output([str(exe)], text=True).strip(), "42")
        # A stale optional object remains on disk but must not participate in linking.
        (output / "extra.o").write_bytes(b"not an object file")
        self.invoke("--disable", "extra")
        self.assertEqual(subprocess.check_output([str(exe)], text=True).strip(), "42")

    def test_individual_module(self):
        self.invoke("--module", "extra", "--enable", "extra", "--profile", "release")
        output = self.root / ".duck/build/release"
        self.assertTrue((output / "core.o").is_file())
        self.assertTrue((output / "extra.o").is_file())
        self.assertFalse((output / "app.o").exists())
        self.assertFalse((output / "Demo.exe").exists())

    def test_undeclared_dependency(self):
        self.write(BASE.replace('depends = ["core"]', 'depends = []', 1))
        result = self.invoke(success=False)
        self.assertIn("unknown function 'Add'", result.stderr)

    def test_module_reference_and_float_abi(self):
        (self.root / "core.dk").write_text(
            "Bump(int& n) { n++ }\ndouble Twice(double value) { return value * 2 }",
            encoding="utf-8")
        (self.root / "app.dk").write_text(
            "Main() { n : 4\nBump(n)\nPrint(n)\nPrint(Twice(1.25)) }", encoding="utf-8")
        self.invoke("--profile", "release")
        exe = self.root / ".duck/build/release" / ("Demo.exe" if os.name == "nt" else "Demo")
        self.assertEqual(subprocess.check_output([str(exe)], text=True).splitlines(), ["5", "2.5"])

    def test_static_container_interface(self):
        (self.root / "core.dk").write_text(
            "Calc #{ int Add(int a, int b) { return a + b } }", encoding="utf-8")
        (self.root / "app.dk").write_text(
            "Main() { Print(Calc.Add(20, 22)) }", encoding="utf-8")
        self.invoke()
        output = self.root / ".duck/build/debug"
        self.assertIn("declare i32 @duck.Calc.Add", (output / "app.ll").read_text())
        exe = output / ("Demo.exe" if os.name == "nt" else "Demo")
        self.assertEqual(subprocess.check_output([str(exe)], text=True).strip(), "42")

    def test_static_field_storage_is_shared(self):
        (self.root / "core.dk").write_text(
            "Stats #{\n int Hits = 40\n Hit() { Hits++ }\n}", encoding="utf-8")
        (self.root / "app.dk").write_text(
            "Main() { Stats.Hit()\nStats.Hits += 1\nPrint(Stats.Hits) }", encoding="utf-8")
        self.invoke()
        output = self.root / ".duck/build/debug"
        self.assertIn("@duck$static.Stats.Hits = global i32 40", (output / "core.ll").read_text())
        self.assertIn("@duck$static.Stats.Hits = external global i32", (output / "app.ll").read_text())
        exe = output / ("Demo.exe" if os.name == "nt" else "Demo")
        self.assertEqual(subprocess.check_output([str(exe)], text=True).strip(), "42")

    def test_imported_field_defaults_and_managed_statics(self):
        (self.root / "core.dk").write_text(
            "Badge\n{\n string Label = \"core\"\n int Level = 2\n}\n"
            "Shop #{\n Badge Featured\n name Owner = \"ann\"\n}", encoding="utf-8")
        (self.root / "app.dk").write_text(
            "Main() { Badge b()\nPrint(b.Label)\nPrint(Shop.Featured.Label + \"/\" + (string)Shop.Owner)\n"
            "Shop.Featured.Label = \"app\" + \"!\"\nPrint(Shop.Featured.Level)\nPrint(Shop.Featured.Label) }",
            encoding="utf-8")
        self.invoke()
        exe = self.root / ".duck/build/debug" / ("Demo.exe" if os.name == "nt" else "Demo")
        self.assertEqual(subprocess.check_output([str(exe)], text=True).splitlines(),
                         ["core", "core/ann", "2", "app!"])

    def test_imported_container_extensions(self):
        (self.root / "core.dk").write_text("Badge\n{\n int Level\n}", encoding="utf-8")
        # Static blocks for an imported container keep its layout and are allowed.
        (self.root / "app.dk").write_text(
            "Badge #{ int Twice(int n) { return n * 2 } }\n"
            "Main() { Badge b()\nb.Level = 21\nPrint(Badge.Twice(b.Level)) }", encoding="utf-8")
        self.invoke()
        exe = self.root / ".duck/build/debug" / ("Demo.exe" if os.name == "nt" else "Demo")
        self.assertEqual(subprocess.check_output([str(exe)], text=True).strip(), "42")
        (self.root / "app.dk").write_text("Badge\n{\n int Extra\n}\nMain() {}", encoding="utf-8")
        result = self.invoke(success=False)
        self.assertIn("cannot extend imported container 'Badge'", result.stderr)

    def test_static_initialization_order_across_modules(self):
        # app imports only mid; core's statics still initialize first, before Main.
        self.write(BASE.replace('depends = ["core"]', 'depends = ["mid"]', 1) +
                   '\n[modules.mid]\nsources = ["mid.dk"]\ndepends = ["core"]\n')
        (self.root / "core.dk").write_text(
            "Core #{\n int Base = Start()\n int Start() { Print(\"core\")\nreturn 40 }\n}", encoding="utf-8")
        (self.root / "mid.dk").write_text(
            "Mid #{\n int Value = Core.Base + 1\n}\nint Peek() { return Core.Base }", encoding="utf-8")
        (self.root / "app.dk").write_text(
            "App #{\n int Total = Mid.Value + 1\n}\nMain() { Print(\"main\")\nPrint(App.Total)\nPrint(Peek()) }",
            encoding="utf-8")
        self.invoke()
        exe = self.root / ".duck/build/debug" / ("Demo.exe" if os.name == "nt" else "Demo")
        self.assertEqual(subprocess.check_output([str(exe)], text=True).splitlines(),
                         ["core", "main", "42", "40"])

    def test_long_interface(self):
        (self.root / "core.dk").write_text(
            "Bump(int64& n) { n++ }\nlong Twice(long n) { return n * 2 }", encoding="utf-8")
        (self.root / "app.dk").write_text(
            "Main() { long n = 5000000000\nBump(n)\nPrint(Twice(n)) }", encoding="utf-8")
        self.invoke("--profile", "release")
        output = self.root / ".duck/build/release"
        self.assertIn("declare i64 @duck.Twice(i64)", (output / "app.ll").read_text())
        exe = output / ("Demo.exe" if os.name == "nt" else "Demo")
        self.assertEqual(subprocess.check_output([str(exe)], text=True).strip(), "10000000002")

    def test_unsigned_interface(self):
        (self.root / "core.dk").write_text(
            "Bump(byte& b, uint& n) { b++\nn++ }\n"
            "uint64 Divide(uint64 n) { return n / (uint64)3 }\n"
            "uint16 Small(uint16 n) { return n }\n"
            "int8 Signed(int8 n) { return n }", encoding="utf-8")
        (self.root / "app.dk").write_text(
            "Main() { uint8 b = 255\nuint32 n = 4294967295\nBump(b, n)\n"
            "Print(b)\nPrint(n)\nPrint(Divide(18446744073709551615))\n"
            "Print(Small(65535))\nPrint(Signed(-128)) }", encoding="utf-8")
        for profile in ("debug", "release"):
            with self.subTest(profile=profile):
                self.invoke("--profile", profile)
                output = self.root / ".duck/build" / profile
                self.assertIn("declare i64 @duck.Divide(i64)", (output / "app.ll").read_text())
                exe = output / ("Demo.exe" if os.name == "nt" else "Demo")
                self.assertEqual(subprocess.check_output([str(exe)], text=True).splitlines(),
                                 ["0", "0", "6148914691236517205", "65535", "-128"])

    def test_transitive_dependency_is_not_implicitly_imported(self):
        self.write(BASE.replace('depends = ["core"]', 'depends = ["extra"]', 1).replace('enabled = false', 'enabled = true'))
        result = self.invoke(success=False)
        self.assertIn("unknown function 'Add'", result.stderr)

    def test_library_cannot_define_entry(self):
        (self.root / "core.dk").write_text("Main() {}", encoding="utf-8")
        result = self.invoke("--module", "core", success=False)
        self.assertIn("library module cannot define Main", result.stderr)

    def test_modules_report_in_build_order(self):
        output = self.invoke("--verbose").stdout
        positions = [output.index(name) for name in ("core.ll", "core.o", "app.ll", "app.o", "Demo")]
        self.assertEqual(positions, sorted(positions), output)

    def test_progress_counts_steps(self):
        output = self.invoke().stdout
        self.assertIn("2 module(s), 0 up to date, 5 steps (debug)", output)
        for step in range(1, 6):
            self.assertIn(f"[{step}/5] ", output)
        self.assertRegex(output, r"\[5/5\] link  Demo")
        self.assertRegex(output, r"Built Demo in \d+\.\ds: ")
        self.assertNotIn("core.ll", output)

    def test_interfaces_are_reused_until_sources_change(self):
        (self.root / "core.dk").write_text(
            "Item\n{\n    int Value = 7\n}\n"
            "Item* Make()\n{\n    Item* made()\n    return ::made\n}\n"
            "int Secret()\n{\n    return 12345 + 1\n}\n"
            "int Add(int a, int b) { return a + b }\n", encoding="utf-8")
        (self.root / "app.dk").write_text(
            "Main()\n{\n    owner :: Make()\n    Print(owner.Value + Add(20, 22) + Secret())\n}\n", encoding="utf-8")
        output = self.root / ".duck/build/debug"
        exe = output / ("Demo.exe" if os.name == "nt" else "Demo")

        first = self.invoke("--verbose").stdout
        self.assertIn("0 interface(s) up to date", first)
        self.assertNotIn("--import", first)
        self.assertFalse((output / "app.dki").exists())  # The entry module has no importers.
        interface = (output / "core.dki").read_text(encoding="utf-8")
        self.assertIn(" 4 made\n", interface)     # Make's body (its local `made`) decides who owns its result.
        self.assertNotIn("12345", interface)      # Secret's body is never read by importers.
        from_sources = (output / "app.ll").read_bytes()

        (output / "app.stamp").unlink()  # Rebuild app alone, from core's interface this time.
        second = self.invoke("--verbose").stdout
        self.assertIn("1 up to date", second)
        self.assertIn("1 interface(s) up to date", second)
        self.assertIn("--import", second)
        self.assertEqual((output / "app.ll").read_bytes(), from_sources)
        self.assertEqual(subprocess.check_output([str(exe)], text=True).strip(), "12395")

        with open(self.root / "core.dk", "a", encoding="utf-8") as core:
            core.write("int Sub(int a, int b) { return a - b }\n")
        third = self.invoke("--verbose").stdout
        self.assertIn("0 interface(s) up to date", third)
        self.assertNotIn("--import", third)
        self.assertIn("Sub", (output / "core.dki").read_text(encoding="utf-8"))

    def test_damaged_interface_is_not_imported(self):
        self.invoke()
        interface = self.root / ".duck/build/debug/core.dki"
        interface.write_text("duck-interface 2\nkey 3 bad\nfiles 0\n", encoding="utf-8")
        result = self.invoke("--verbose").stdout
        self.assertIn("1 up to date", result)  # core rebuilds to replace it; app is unaffected.
        self.assertIn("0 interface(s) up to date", result)
        self.assertNotIn("--import", result)
        self.assertIn("duck-interface 2\nkey 16 ", (self.root / ".duck/build/debug/core.dki").read_text(encoding="utf-8"))

    def test_unchanged_modules_are_skipped(self):
        output = self.root / ".duck/build/debug"
        exe = output / ("Demo.exe" if os.name == "nt" else "Demo")
        run = lambda: subprocess.check_output([str(exe)], text=True).strip()
        self.assertIn("0 up to date, 5 steps", self.invoke().stdout)
        core_object = (output / "core.o").stat().st_mtime_ns

        self.assertIn("2 module(s), 2 up to date, 0 steps", self.invoke().stdout)
        self.assertEqual(run(), "42")

        (self.root / "app.dk").write_text("Main() { Print(Add(40, 2) + 1) }", encoding="utf-8")
        changed_app = self.invoke("--verbose").stdout
        self.assertIn("1 up to date, 3 steps", changed_app)     # app's duckc and clang, then the link
        self.assertIn("--import", changed_app)                   # core unchanged: read from its interface
        self.assertEqual((output / "core.o").stat().st_mtime_ns, core_object)
        self.assertEqual(run(), "43")

        exe.unlink()
        self.assertIn("2 up to date, 1 steps", self.invoke().stdout)  # only the link
        self.assertEqual(run(), "43")

        (self.root / "core.dk").write_text("int Add(int a, int b) { return a * b }", encoding="utf-8")
        self.assertIn("0 up to date, 5 steps", self.invoke().stdout)   # app depends on core: both rebuild
        self.assertEqual(run(), "81")

        self.assertIn("0 up to date", self.invoke("--profile", "release").stdout)
        self.assertIn("2 up to date, 0 steps", self.invoke().stdout)    # debug outputs were left alone

    def test_broken_dependency_is_reported_once(self):
        (self.root / "core.dk").write_text("int Add(int a, int b) {", encoding="utf-8")
        result = self.invoke(success=False)
        self.assertEqual(result.stderr.count("is still open"), 1, result.stderr)
        self.assertNotIn("app.ll", result.stdout)

    def test_failure_does_not_publish(self):
        (self.root / "app.dk").write_text("Main() { Missing() }", encoding="utf-8")
        self.invoke(success=False)
        self.assertFalse((self.root / ".duck/build/debug/core.o").exists())

    def test_failed_rebuild_preserves_artifacts(self):
        self.invoke()
        output = self.root / ".duck/build/debug"
        before = {path.name: path.read_bytes() for path in output.iterdir()}
        (self.root / "core.dk").write_text("int Add(int a, int b) { return 99 }", encoding="utf-8")
        (self.root / "bad.o").write_bytes(b"invalid native object")
        self.write(BASE + '\n[link]\nlibraries = ["bad.o"]\n')
        self.invoke(success=False)
        self.assertEqual({path.name: path.read_bytes() for path in output.iterdir()}, before)

    def test_toolchain_configuration_and_cli_precedence(self):
        compiler = os.path.relpath(options.compiler, self.root).replace("\\", "/")
        self.write(BASE + "\n[toolchain]\ncompiler = '" + compiler + "'\nclang = '" + options.clang + "'\n")
        result = subprocess.run([options.builder, "build", str(self.project)],
                                capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.write(BASE + '\n[toolchain]\ncompiler = "missing-compiler"\nclang = "missing-clang"\n')
        self.invoke()

    def test_loose_float_math_is_refused(self):
        # Options that reorder, fuse or approximate float math break determinism.
        def run(variable, value, *args):
            env = dict(os.environ)
            env.pop("CCC_OVERRIDE_OPTIONS", None)
            env.pop("EMCC_CFLAGS", None)
            env[variable] = value
            return subprocess.run([options.builder, "build", str(self.project), "--compiler", options.compiler,
                                   "--clang", options.clang, *args], capture_output=True, text=True, timeout=60, env=env)
        for value in ("+-ffast-math", "^-Ofast", "+-ffp-contract=fast", "+-fassociative-math",
                      "+-fdenormal-fp-math=preserve-sign", "+-mllvm +--enable-unsafe-fp-math"):
            result = run("CCC_OVERRIDE_OPTIONS", value)
            self.assertNotEqual(result.returncode, 0, value)
            self.assertIn("CCC_OVERRIDE_OPTIONS has", result.stderr)
            self.assertIn("float math", result.stderr)
        # emcc's options are checked for wasm64, before the SDK is looked for.
        result = run("EMCC_CFLAGS", "-sJSPI -ffast-math", "--target", "wasm64", "--emcc", "missing-emcc")
        self.assertIn("EMCC_CFLAGS has -ffast-math", result.stderr)
        # Options that keep float math exact are fine.
        for value in ("+-fno-fast-math", "+-ffp-contract=off", "+-ffp-model=strict", "+-fdenormal-fp-math=ieee"):
            result = run("CCC_OVERRIDE_OPTIONS", value)
            self.assertEqual(result.returncode, 0, value + ": " + result.stdout + result.stderr)
        result = run("EMCC_CFLAGS", "-ffast-math")  # not a wasm64 build: emcc does not run
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_changed_clang_options_rebuild(self):
        # Options that the environment adds to clang are part of what an output is built from.
        def steps(value):
            env = dict(os.environ, CCC_OVERRIDE_OPTIONS=value)
            result = subprocess.run([options.builder, "build", str(self.project), "--compiler", options.compiler,
                                     "--clang", options.clang], capture_output=True, text=True, timeout=60, env=env)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            return result.stdout
        steps("+-ffp-contract=off")
        self.assertIn(", 0 steps", steps("+-ffp-contract=off"))
        self.assertNotIn(", 0 steps", steps("+-fno-fast-math"))

    def test_web_settings(self):
        # Checked when the project is read, for every target.
        for text, message in (
                ('memory = 128', "web.memory must be a nonempty string"),
                ('memory = "128"', 'web.memory must be a size such as'),
                ('stack = "100KB"', "web.stack must be a multiple of 64KB"),
                ('max_memory = "1GB"', "web.max_memory needs web.memory_growth = true"),
                ('memory = "2GB"\nmax_memory = "1GB"\nmemory_growth = true', "web.memory is larger than web.max_memory"),
                ('memory = "16MB"\nstack = "16MB"', "web.stack must be smaller than web.memory"),
                ('jspi = "yes"', "web.jspi must be true or false"),
                ('runtime_methods = ["FS,x"]', "not a JavaScript name"),
                ('growth = true', "web: unknown keys: growth")):
            self.write(BASE + "\n[web]\n" + text + "\n")
            self.assertIn(message, self.invoke(success=False).stderr)
        self.write(BASE + '\n[web]\nmemory = "32MB"\nmax_memory = "8GB"\nmemory_growth = true\nstack = "1MB"\njspi = true\n')
        self.invoke()

    def test_missing_library(self):
        self.write(BASE + '\n[link]\nlibraries = ["missing.lib"]\n')
        result = self.invoke(success=False)
        self.assertIn("library file not found", result.stderr)

    def test_invalid_float_casts_trap(self):
        # Suppress Windows crash dialogs for deliberate LLVM traps in child processes.
        previous = None
        if os.name == "nt":
            import ctypes
            previous = ctypes.windll.kernel32.SetErrorMode(0x0001 | 0x0002)
        try:
            for cast in ("(int)(0.0 / 0.0)", "(long)(1.0 / 0.0)",
                         "(int)2147483648.0", "(long)9223372036854775808.0",
                         "(int)Exact(-2147483648.5)"):
                with self.subTest(cast=cast):
                    (self.root / "app.dk").write_text("double Exact(double n) { return n }\nMain() { Print(" + cast + ") }", encoding="utf-8")
                    self.invoke("--profile", "release")
                    exe = self.root / ".duck/build/release" / ("Demo.exe" if os.name == "nt" else "Demo")
                    result = subprocess.run([str(exe)], capture_output=True, timeout=10)
                    self.assertNotEqual(result.returncode, 0)
        finally:
            if previous is not None:
                ctypes.windll.kernel32.SetErrorMode(previous)

    def duck_test(self, *args, status=0):
        result = subprocess.run([options.builder, "test", str(self.project), "--compiler", options.compiler,
                                 "--clang", options.clang, *args], capture_output=True, text=True, timeout=120)
        self.assertEqual(result.returncode, status, result.stdout + result.stderr)
        return result.stdout

    def add_tests(self):
        (self.root / "core.dk").write_text(
            "Core #{ int Add(int a, int b) { return a + b } }\n"
            "T{\n Adds() { T.AreEqual(Add(1, 2), 3) }\n Zero() { T.AreEqual(Add(0, 0), 0) }\n}\n", encoding="utf-8")
        (self.root / "app.dk").write_text(
            'App #{ int Twice(int n) { return Core.Add(n, n) } }\n'
            'T{\n Doubles() { T.AreEqual(Twice(2), 4) }\n}\n'
            'Main() { Print("program ran") }\n', encoding="utf-8")

    def test_duck_test_builds_and_runs_each_module_separately(self):
        self.add_tests()
        output = self.duck_test()
        self.assertIn("== module core\n", output)
        self.assertIn("PASS Core.Adds\n", output)
        self.assertIn("== module app\n", output)
        self.assertIn("PASS App.Doubles\n", output)
        self.assertNotIn("program ran", output)
        tests = self.root / ".duck/build/debug/tests"
        suffix = ".exe" if os.name == "nt" else ""
        self.assertTrue((tests / f"Demo.core.test{suffix}").exists())
        self.assertTrue((tests / f"Demo.app.test{suffix}").exists())
        # Testing leaves the program's own output alone.
        self.assertFalse((self.root / f".duck/build/debug/Demo{suffix}").exists())

    def test_incremental_test_objects_follow_module_changes(self):
        self.add_tests()
        self.duck_test()
        directory = self.root / ".duck/build/debug/tests"

        def stamps():
            return {p.name: p.stat().st_mtime_ns for p in directory.glob("*.cache")}

        original = stamps()
        self.assertEqual(set(original), {"core.test.cache", "core.library.cache", "app.test.cache"})
        self.assertIn("PASS App.Doubles", self.duck_test("--filter", "Doubles"))
        self.assertEqual(stamps(), original)

        app = self.root / "app.dk"
        app.write_text(app.read_text().replace("Doubles()", "TwiceAsMuch()"), encoding="utf-8")
        self.assertIn("App.TwiceAsMuch", self.duck_test("--list"))
        updated = stamps()
        self.assertNotEqual(updated.pop("app.test.cache"), original.pop("app.test.cache"))
        self.assertEqual(updated, original)

        core = self.root / "core.dk"
        core.write_text(core.read_text().replace("return a + b", "return 0"), encoding="utf-8")
        self.assertIn("FAIL App.TwiceAsMuch", self.duck_test("--module", "app", status=1))

    def test_program_build_is_independent_of_tests(self):
        self.add_tests()
        self.invoke()
        exe = self.root / ".duck/build/debug" / ("Demo.exe" if os.name == "nt" else "Demo")
        before = exe.read_bytes()
        self.duck_test()
        self.assertEqual(exe.read_bytes(), before)
        self.assertEqual(subprocess.check_output([str(exe)], text=True).strip(), "program ran")
        self.assertFalse((self.root / ".duck/build/debug/core.test.o").exists())

    def test_duck_test_selection(self):
        self.add_tests()
        output = self.duck_test("--module", "core")
        self.assertIn("PASS Core.Adds\n", output)
        self.assertNotIn("App.Doubles", output)
        output = self.duck_test("--filter", "Doubles")
        self.assertIn("PASS App.Doubles\n", output)
        self.assertNotIn("PASS Core", output)
        listed = self.duck_test("--list")
        self.assertIn("Core.Adds\nCore.Zero\n", listed)
        self.assertNotIn("RUN ", listed)
        self.assertIn("no test matches", self.run_failing("--filter", "Missing"))

    def run_failing(self, *args):
        result = subprocess.run([options.builder, "test", str(self.project), "--compiler", options.compiler,
                                 "--clang", options.clang, *args], capture_output=True, text=True, timeout=120)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        return result.stdout + result.stderr

    def test_duck_test_reports_failures(self):
        self.add_tests()
        (self.root / "app.dk").write_text(
            'App #{ Noop() {} }\nT{\n Bad() { T.Fail("nope") }\n}\nMain() { }\n', encoding="utf-8")
        output = self.run_failing()
        self.assertIn(f'{self.root / "app.dk"}:3:', output.replace("/", os.sep))
        self.assertIn("test App.Bad: T.Fail", output)
        self.assertIn("PASS Core.Adds\n", output)
        self.assertIn("1 module(s) failed, 1 passed", output)

    def test_parallel_jobs_run_selected_cases_once_and_report_failures(self):
        self.add_tests()
        (self.root / "app.dk").write_text(
            'App #{ Noop() {} }\nT{\n Hit() { T.Fail() }\n HitAgain() {}\n Miss() {}\n}\nMain() {}\n',
            encoding="utf-8")
        output = self.duck_test("--jobs", "4", "--filter", "Hit", status=1)
        self.assertCountEqual([s for s in output.splitlines() if s.startswith("RUN ")],
                              ["RUN  App.Hit", "RUN  App.HitAgain"])
        self.assertIn("FAIL App.Hit\n", output)
        self.assertIn("PASS App.HitAgain\n", output)
        self.assertIn("1 passed, 1 failed, 2 total", output)
        self.assertIn("no test matches", self.run_failing("--jobs=4", "--filter", "Missing"))
        self.assertIn("--jobs requires a positive whole number", self.run_failing("--jobs", "0"))

    def test_duck_test_without_tests(self):
        self.assertIn("no tests found", self.duck_test())

    def test_duck_test_on_a_library_project(self):
        self.add_tests()
        self.write('version = 1\n[project]\nname = "Lib"\nkind = "library"\n[modules.core]\nsources = ["core.dk"]\n')
        self.assertIn("PASS Core.Adds\n", self.duck_test())

    SCHEDULED = (
        'extern "C" void* getenv(cstring key)\n'
        'App #{ int Slow(int n) { int t = 0\nfor i : 0...n { t += i }\nreturn t } }\n'
        'T{\n Sums() {\n  a : Slow(100)\n  b : Slow(10)\n  T.AreEqual(a + b, 5105)\n CHECK }\n}\n'
        'Main() { }\n')

    def scheduled_project(self, check=""):
        (self.root / "app.dk").write_text(self.SCHEDULED.replace("CHECK", check), encoding="utf-8")

    def test_compare_schedules_reports_every_candidate(self):
        self.scheduled_project()
        output = self.duck_test("--compare-schedules", "--samples", "3")
        self.assertIn("dependency analysis accepted", output)
        self.assertIn("== module app: 3 sample(s) per schedule", output)
        for name in ("sequential: median", "workers=2: median", "workers=4: median", "workers=auto: median"):
            self.assertIn(name, output)
        self.assertIn("preferred: ", output)
        self.assertNotIn("DISCARDED", output)

    def test_compare_schedules_discards_failing_candidates(self):
        self.scheduled_project('T.IsTrue(getenv("DUCK_WORKERS") == null)\n')
        output = self.duck_test("--compare-schedules", "--samples", "2")
        self.assertIn("workers=2: DISCARDED (test failed: App.Sums)", output)
        self.assertIn("workers=4: DISCARDED", output)
        self.assertIn("sequential: median", output)
        self.assertIn("workers=auto: median", output)

    def test_compare_schedules_requires_a_passing_baseline(self):
        self.scheduled_project("T.Fail()\n")
        self.assertIn("sequential baseline did not pass", self.run_failing("--compare-schedules", "--samples", "1"))

    def test_compare_schedules_without_tasks_has_nothing_to_compare(self):
        self.add_tests()
        self.assertIn("scheduled no tasks", self.duck_test("--compare-schedules", "--samples", "1"))

    def test_compare_schedules_filter_and_validation(self):
        self.scheduled_project()
        self.assertIn("no test matches", self.run_failing("--compare-schedules", "--samples", "1", "--filter", "Missing"))
        self.assertIn("positive whole number", self.run_failing("--compare-schedules", "--samples", "0"))
        self.assertIn("cannot be combined", self.run_failing("--compare-schedules", "--list"))

    def test_filter_is_only_for_duck_test(self):
        result = self.invoke("--filter", "x", success=False)
        self.assertIn("unknown option: --filter", result.stderr)

    def test_duck_test_caches_links_and_interfaces(self):
        self.add_tests()
        self.duck_test()
        tests = self.root / ".duck/build/debug/tests"
        suffix = ".exe" if os.name == "nt" else ""
        app_exe = tests / f"Demo.app.test{suffix}"
        core_exe = tests / f"Demo.core.test{suffix}"
        self.assertTrue((tests / "core.dki").exists())
        self.assertTrue((tests / f"Demo.app.test{suffix}.link.stamp").exists())
        app_mtime = app_exe.stat().st_mtime_ns
        core_mtime = core_exe.stat().st_mtime_ns
        # Warm repeat runs and --list skip relinking.
        self.assertIn("PASS App.Doubles", self.duck_test("--filter", "Doubles"))
        self.assertIn("App.Doubles", self.duck_test("--list"))
        self.assertEqual(app_exe.stat().st_mtime_ns, app_mtime)
        self.assertEqual(core_exe.stat().st_mtime_ns, core_mtime)
        # Editing app relinks app.test but leaves core.test alone.
        app = self.root / "app.dk"
        app.write_text(app.read_text().replace("Doubles()", "DoublesAgain()"), encoding="utf-8")
        self.assertIn("App.DoublesAgain", self.duck_test("--list"))
        self.assertNotEqual(app_exe.stat().st_mtime_ns, app_mtime)
        self.assertEqual(core_exe.stat().st_mtime_ns, core_mtime)

    def test_duck_test_skips_referenced_projects_by_default(self):
        lib_dir = self.root / "lib"
        lib_dir.mkdir()
        (lib_dir / "lib.dk").write_text(
            'Lib #{ int One() { return 1 } }\nT{\n GivesOne() { T.AreEqual(Lib.One(), 1) }\n}\n',
            encoding="utf-8")
        (lib_dir / "Lib.dkp").write_text(
            'version = 1\n[project]\nname = "Lib"\nkind = "library"\n'
            '[modules.libmod]\nsources = ["lib.dk"]\n',
            encoding="utf-8")
        (self.root / "app.dk").write_text(
            'App #{ int Two() { return Lib.One() + 1 } }\n'
            'T{\n GivesTwo() { T.AreEqual(App.Two(), 2) }\n}\nMain() {}\n',
            encoding="utf-8")
        self.write(
            'version = 1\nreferences = ["lib/Lib.dkp"]\n[project]\nname = "Demo"\nentry = "app"\n'
            '[modules.app]\nsources = ["app.dk"]\ndepends = ["libmod"]\n')
        default_out = self.duck_test()
        self.assertIn("PASS App.GivesTwo\n", default_out)
        self.assertNotIn("Lib.GivesOne", default_out)
        all_out = self.duck_test("--include-references")
        self.assertIn("PASS Lib.GivesOne\n", all_out)
        self.assertIn("PASS App.GivesTwo\n", all_out)
        ref_only = self.duck_test("--module", "libmod")
        self.assertIn("PASS Lib.GivesOne\n", ref_only)
        self.assertNotIn("App.GivesTwo", ref_only)

    def test_duck_test_timings_and_slowest(self):
        self.add_tests()
        output = self.duck_test("--slowest", "1")
        self.assertIn("Slowest tests (top 1):", output)
        tests = self.root / ".duck/build/debug/tests"
        self.assertTrue((tests / "Demo.app.timings").exists())
        self.assertIn("App.Doubles", (tests / "Demo.app.timings").read_text(encoding="utf-8"))
        self.assertIn("positive whole number", self.run_failing("--slowest", "0"))

    def test_duck_test_opt_deps_uses_separate_cache(self):
        self.add_tests()
        self.duck_test()
        tests = self.root / ".duck/build/debug/tests"
        debug_cache = tests / "core.library.cache"
        before = debug_cache.stat().st_mtime_ns
        output = self.duck_test("--opt-deps")
        self.assertIn("PASS App.Doubles\n", output)
        self.assertTrue((tests / "core.O2.library.cache").exists())
        self.assertEqual(debug_cache.stat().st_mtime_ns, before)

    def test_duck_test_exclude_filters_list_and_run(self):
        self.add_tests()
        listed = self.duck_test("--list", "--exclude", "Zero")
        self.assertIn("Core.Adds\n", listed)
        self.assertNotIn("Core.Zero", listed)
        self.assertIn("App.Doubles\n", listed)
        output = self.duck_test("--filter", "Core.", "--exclude", "Zero")
        self.assertIn("PASS Core.Adds\n", output)
        self.assertNotIn("Core.Zero", output)
        self.assertIn("no test matches", self.run_failing("--filter", "Core.Adds", "--exclude", "Adds"))

    def test_duck_test_failed_persists_merges_and_clears(self):
        self.add_tests()
        (self.root / "app.dk").write_text(
            'App #{ Noop() {} }\nT{\n BadOne() { T.Fail("1") }\n BadTwo() { T.Fail("2") }\n Good() {}\n}\nMain() {}\n',
            encoding="utf-8")
        # Initially no failures recorded -> exits 0 cleanly.
        self.assertIn("no failed tests to re-run", self.duck_test("--failed"))
        # Full run records both failures.
        self.duck_test(status=1)
        failed_only = self.duck_test("--failed", status=1)
        self.assertIn("FAIL App.BadOne\n", failed_only)
        self.assertIn("FAIL App.BadTwo\n", failed_only)
        self.assertNotIn("App.Good", failed_only)
        self.assertNotIn("Core.Adds", failed_only)
        # Fix BadOne and run only --filter BadOne -> BadOne clears while BadTwo stays recorded.
        (self.root / "app.dk").write_text(
            'App #{ Noop() {} }\nT{\n BadOne() {}\n BadTwo() { T.Fail("2") }\n Good() {}\n}\nMain() {}\n',
            encoding="utf-8")
        self.assertIn("PASS App.BadOne\n", self.duck_test("--filter", "BadOne"))
        remaining = self.duck_test("--failed", status=1)
        self.assertNotIn("App.BadOne", remaining)
        self.assertIn("FAIL App.BadTwo\n", remaining)
        # Fix BadTwo -> --failed passes and clears the .failed file.
        (self.root / "app.dk").write_text(
            'App #{ Noop() {} }\nT{\n BadOne() {}\n BadTwo() {}\n Good() {}\n}\nMain() {}\n',
            encoding="utf-8")
        self.assertIn("PASS App.BadTwo\n", self.duck_test("--failed"))
        self.assertIn("no failed tests to re-run", self.duck_test("--failed"))

    def test_duck_test_fast_and_max_ms_use_timings_cache(self):
        self.add_tests()
        self.duck_test()
        tests = self.root / ".duck/build/debug/tests"
        # Seed synthetic timings: Core.Zero is 2000ms (slow), Core.Adds is 1ms (fast).
        (tests / "Demo.core.timings").write_text("1000000 Core.Adds\n2000000000 Core.Zero\n", encoding="utf-8")
        fast_list = self.duck_test("--module", "core", "--fast", "--list")
        self.assertIn("Core.Adds\n", fast_list)
        self.assertNotIn("Core.Zero", fast_list)
        fast_run = self.duck_test("--module", "core", "--max-ms", "100")
        self.assertIn("PASS Core.Adds\n", fast_run)
        self.assertNotIn("Core.Zero", fast_run)
        # Validation checks.
        self.assertIn("cannot be combined", self.run_failing("--fast", "--max-ms", "100"))
        self.assertIn("positive whole number", self.run_failing("--max-ms", "0"))
        self.assertIn("cannot be combined", self.run_failing("--compare-schedules", "--fast"))
        self.assertIn("unknown option: --fast", self.invoke("--fast", success=False).stderr)

    def test_persistent_worker_recovers_from_crash_and_runs_remaining_tests(self):
        self.add_tests()
        (self.root / "app.dk").write_text(
            'App #{ Noop() {} }\nT{\n'
            ' A_Good() { T.AreEqual(1, 1) }\n'
            ' B_Crash() { int [3] xs\n int i = 3\n Print(xs[i]) }\n'
            ' C_After() { T.AreEqual(2, 2) }\n'
            '}\nMain() {}\n',
            encoding="utf-8")
        # Force 2 workers (or 1 worker with --slowest) so the same worker must recover and finish C_After.
        output = self.duck_test("--module", "app", "--jobs", "1", "--slowest", "3", status=1)
        self.assertIn("PASS App.A_Good\n", output)
        self.assertIn("App.B_Crash stopped with exit code", output)
        self.assertIn("PASS App.C_After\n", output)
        self.assertIn("2 passed, 1 failed, 3 total", output)

    def test_persistent_workers_share_setup_once_and_isolate_resets_per_case(self):
        self.add_tests()
        (self.root / "app.dk").write_text(
            'App #{ int Count = 0 }\nT{\n'
            ' SetupOnce() { Count += 10 }\n'
            ' One() { Count += 1\n T.IsTrue(Count >= 11) }\n'
            ' Two() { Count += 1\n T.IsTrue(Count >= 11) }\n'
            '}\nMain() {}\n',
            encoding="utf-8")
        # Both worker mode and --isolate pass with SetupOnce().
        out_worker = self.duck_test("--module", "app", "--jobs", "1", "--slowest", "2")
        self.assertIn("2 passed, 0 failed, 2 total", out_worker)
        out_iso = self.duck_test("--module", "app", "--jobs", "1", "--isolate")
        self.assertIn("2 passed, 0 failed, 2 total", out_iso)

    def test_linux_target(self):
        # A Linux program from any system: natively on Linux, otherwise with
        # clang, a Linux sysroot and lld.
        import platform
        self.assertIn("unknown target", self.invoke("--target", "beos", success=False).stderr)
        native_linux = sys.platform.startswith("linux") and platform.machine() in ("x86_64", "AMD64")
        sysroot = os.environ.get("DUCK_LINUX_SYSROOT", "")
        if not native_linux:
            environment = {k: v for k, v in os.environ.items() if k != "DUCK_LINUX_SYSROOT"}
            result = subprocess.run([options.builder, "build", str(self.project), "--compiler", options.compiler,
                                     "--clang", options.clang, "--target", "linux"],
                                    capture_output=True, text=True, timeout=60, env=environment)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("needs a Linux sysroot", result.stderr)
            self.assertIn("not a x86_64-linux-gnu sysroot",
                          self.invoke("--target", "linux", "--sysroot", str(self.root), success=False).stderr)
            if not sysroot:
                self.skipTest("set DUCK_LINUX_SYSROOT to cross-build a Linux program")
        self.invoke("--target", "linux")
        program = self.root / ".duck/build/linux/debug/Demo"
        self.assertEqual(program.read_bytes()[:4], b"ELF")
        self.assertFalse((self.root / ".duck/build/debug").exists())
        if native_linux:
            self.assertEqual(subprocess.check_output([str(program)], text=True).strip(), "42")

    @unittest.skipUnless(os.environ.get("DUCK_LINUX_SYSROOT"), "set DUCK_LINUX_SYSROOT to cross-build a Linux program")
    def test_changed_standard_library_rebuilds(self):
        # Every library beside duckc, not only some, is part of what a program is built from.
        tools = self.root / "tools"
        tools.mkdir()
        compiler = Path(options.compiler)
        shutil.copy2(compiler, tools)
        shutil.copytree(compiler.parent / "linux-x86_64", tools / "linux-x86_64")
        (self.root / "app.dk").write_text("""Main()
{
    Print(Add(20, 22))
    server :: Http.Serve("127.0.0.1", 0)
    Print(server.Port())
}
""", encoding="utf-8")
        build = ("--target", "linux", "--compiler", str(tools / compiler.name))
        self.invoke(*build)
        self.assertIn(", 0 steps", self.invoke(*build).stdout)
        for library in ("net", "crypto", "db", "http", "json"):
            with self.subTest(library=library):
                file = tools / f"linux-x86_64/libduck_{library}.a"
                os.utime(file, (1_000_000_000, 1_000_000_000))
                self.assertNotIn(", 0 steps", self.invoke(*build).stdout)

    def test_program_named_like_a_module(self):
        # The program's link stamp must not be the module's stamp, also where
        # the program has no extension (Linux) and case does not count (Windows).
        self.write(BASE.replace('name = "Demo"', 'name = "App"'))
        targets = [()]
        if os.environ.get("DUCK_LINUX_SYSROOT") or sys.platform.startswith("linux"):
            targets.append(("--target", "linux"))
        for target in targets:
            with self.subTest(target=target):
                self.invoke(*target)
                self.assertIn(", 0 steps", self.invoke(*target).stdout)

    def test_link_native_object(self):
        source = self.root / "native.c"
        source.write_text("int duck_native_marker(void) { return 7; }", encoding="utf-8")
        native = self.root / "native.o"
        subprocess.run([options.clang, "-c", str(source), "-o", str(native)], check=True, capture_output=True)
        self.write(BASE + '\n[link]\nlibraries = ["native.o"]\nlibrary_paths = ["."]\n')
        self.invoke()


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0], *rest])
