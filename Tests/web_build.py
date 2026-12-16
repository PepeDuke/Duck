"""The wasm64 side of duck build: the [web] table, the standard libraries' web
builds beside duckc, and what makes a program link again. Needs Emscripten.

python Tests/web_build.py --builder PATH --compiler PATH --emcc PATH --node PATH
"""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

PROJECT = """version = 1
references = ["engine/Engine.dkp"]
[project]
name = "Demo"
entry = "app"
[modules.app]
sources = ["app.dk"]
depends = ["engine"]
"""
ENGINE = """version = 1
[project]
name = "Engine"
kind = "library"
[web]
jspi = true
memory = "32MB"
max_memory = "1GB"
memory_growth = true
runtime_methods = ["FS"]
[modules.engine]
sources = ["engine.dk"]
"""
# Each library's web build, in one program.
APP = """Main()
{
    Print(Seven())
    document :: Json.Parse("[4, 2]")
    Print(document.Root().Count())
    byte [8] key
    Print(Crypto.Random(&key[0], 8))
    %s
}
"""
WAIT = 'request :: Http.Get("http://127.0.0.1:1/")\n    request.Wait()'


def main(args):
    with tempfile.TemporaryDirectory(prefix="duck web & ", ignore_cleanup_errors=True) as temporary:
        root = Path(temporary)
        # A toolchain of its own, so that the test can break it.
        tools = root / "tools"
        tools.mkdir()
        compiler = tools / Path(args.compiler).name
        shutil.copy2(args.compiler, compiler)
        shutil.copytree(Path(args.compiler).parent / "web", tools / "web")
        (root / "engine").mkdir()
        (root / "engine/Engine.dkp").write_text(ENGINE)
        (root / "engine/engine.dk").write_text("int Seven() { return 7 }")
        (root / "app.dk").write_text(APP % "")
        directory = root / ".duck/build/wasm64/debug"

        def build(project=PROJECT, success=True, flags="", extra=()):
            (root / "Demo.dkp").write_text(project)
            env = {k: v for k, v in os.environ.items() if k != "EMCC_CFLAGS"}
            if flags:
                env["EMCC_CFLAGS"] = flags
            result = subprocess.run([args.builder, "build", root / "Demo.dkp", "--compiler", compiler, "--target", "wasm64",
                                     "--emcc", args.emcc, *extra],
                                    capture_output=True, encoding="utf-8", errors="replace", env=env)
            assert (result.returncode == 0) == success, result.stdout + result.stderr
            return result.stdout + result.stderr

        def output(errors=False):
            result = subprocess.run([args.node, directory / "Demo.js"], capture_output=True, text=True, timeout=60)
            return result.stderr if errors else result.stdout.split()

        # The engine's settings reach the link, and each library is compiled once.
        text = build(extra=("--verbose",))
        for option in ("-sJSPI=1", "-sINITIAL_MEMORY=33554432", "-sMAXIMUM_MEMORY=1073741824", "-sALLOW_MEMORY_GROWTH=1",
                       "-sEXPORTED_RUNTIME_METHODS=FS"):
            assert option in text, (option, text)
        assert "emcc Crypto" in text and "emcc Json" in text and "emcc Http" not in text, text
        assert output() == ["7", "2", "1"], output()
        assert ", 0 steps" in build()

        # A setting or an EMCC_CFLAGS option alone makes the program link again;
        # the project's own setting wins over the engine's.
        text = build(PROJECT + '[web]\nmemory = "64MB"\n', extra=("--verbose",))
        assert "-sINITIAL_MEMORY=67108864" in text and "-sINITIAL_MEMORY=33554432" not in text and "-sJSPI=1" in text, text
        assert "emcc Crypto" not in text, text
        assert ", 0 steps" not in build(), "a changed setting did not link again"
        assert ", 0 steps" in build()
        assert ", 0 steps" not in build(flags="-sSTACK_SIZE=1MB"), "changed EMCC_CFLAGS did not build again"
        assert ", 0 steps" in build(flags="-sSTACK_SIZE=1MB")
        build()

        # A changed library file compiles that library again, and only that one.
        with (tools / "web/Json/Json.cpp").open("a") as source:
            source.write("\n// changed\n")
        text = build()
        assert "emcc Json" in text and "emcc Crypto" not in text, text

        # Http's Wait needs JSPI. The program says so when one cannot block.
        (root / "app.dk").write_text(APP % WAIT)
        build()
        assert "jspi = true" not in output(errors=True), "warned with JSPI on"
        build(PROJECT + "[web]\njspi = false\n")
        assert "jspi = true" in output(errors=True)
        (root / "app.dk").write_text(APP % 'request :: Http.Get("http://127.0.0.1:1/")\n    Print(request.Done())')
        build(PROJECT + "[web]\njspi = false\n")
        assert "jspi = true" not in output(errors=True), "warned without a Wait"

        # A broken toolchain is named, not left to the linker.
        (tools / "web/Json/Json.cpp").unlink()
        assert "the web build of Json is incomplete" in build(success=False)
        shutil.rmtree(tools / "web")
        assert "keep the web folder beside duckc" in build(success=False)
    print("web build: passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    for option in ("builder", "compiler", "emcc", "node"):
        parser.add_argument("--" + option, required=True)
    main(parser.parse_args())
