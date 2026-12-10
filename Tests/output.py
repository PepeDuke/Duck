"""Print and PrintErr as a service uses them: whole lines under threads, lines
that reach a pipe at once (and before a crash), and errors on stderr."""
import argparse
from pathlib import Path
import subprocess
import tempfile
import time
import unittest

parser = argparse.ArgumentParser()
parser.add_argument('--compiler', required=True)
parser.add_argument('--clang', required=True)
options, rest = parser.parse_known_args()


class OutputTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix='duck output ')
        self.root = Path(self.directory.name)

    def tearDown(self):
        self.directory.cleanup()

    def build(self, source, stem='main'):
        path, ir, exe = self.root / f'{stem}.dk', self.root / f'{stem}.ll', self.root / f'{stem}.exe'
        path.write_text(source, encoding='utf-8')
        for command in ([options.compiler, path, '-o', ir], [options.clang, '-O2', '-w', ir, '-o', exe]):
            result = subprocess.run([str(c) for c in command], capture_output=True, timeout=600)
            self.assertEqual(result.returncode, 0, result.stderr.decode(errors='replace'))
        return exe

    def test_streams(self):
        exe = self.build('''Main()
{
    Print("out one")
    PrintErr("err one")
    PrintErr(42)
    PrintErr(-0.5)
    PrintErr(true)
    PrintErr('Z')
    name n = "named"
    PrintErr(n)
    string s = "line " + (string)3
    PrintErr(s)
    Print("out two")
}
''')
        result = subprocess.run([str(exe)], capture_output=True, timeout=60)
        self.assertEqual(result.stdout.replace(b'\r\n', b'\n'), b'out one\nout two\n')
        # Windows writes both streams in text mode, so a newline is \r\n there.
        self.assertEqual(result.stderr.replace(b'\r\n', b'\n'), b'err one\n42\n-0.5\n1\nZ\nnamed\nline 3\n')

    def test_long_error_line(self):
        exe = self.build('''Main()
{
    string s = "x"
    for i : 0; i < 13; i++
        s = s + s
    PrintErr(s)
}
''')
        result = subprocess.run([str(exe)], capture_output=True, timeout=60)
        self.assertEqual(result.stderr.replace(b'\r\n', b'\n'), b'x' * 8192 + b'\n')

    def test_line_reaches_a_pipe_before_a_crash(self):
        # Before this, the C library held piped output in its buffer, and a
        # trap lost it.
        exe = self.build('''Main()
{
    Print("before the crash")
    int [2] values
    int i = 5
    Print(values[i])
}
''')
        result = subprocess.run([str(exe)], capture_output=True, timeout=60)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(result.stdout.replace(b'\r\n', b'\n'), b'before the crash\n')

    def test_line_arrives_while_running(self):
        exe = self.build('''Main()
{
    Print("ready")
    Sleep(20.0)
}
''')
        process = subprocess.Popen([str(exe)], stdout=subprocess.PIPE)
        try:
            start = time.monotonic()
            line = process.stdout.readline()
            self.assertEqual(line.rstrip(b'\r\n'), b'ready')
            self.assertLess(time.monotonic() - start, 10)
        finally:
            process.kill()
            process.wait()

    def test_threads_never_mix_lines(self):
        # A background task and the main thread print long lines at once.
        # Text is written a character at a time, so without the lock the
        # lines would interleave.
        exe = self.build('''Spam()
{
    for i : 0; i < 3000; i++
        Print("''' + 'b' * 100 + '''")
}
Main()
{
    worker : P{ Spam() }
    for i : 0; i < 3000; i++
        Print("''' + 'a' * 100 + '''")
    worker.Join()
}
''')
        result = subprocess.run([str(exe)], capture_output=True, timeout=120)
        self.assertEqual(result.returncode, 0, result.stderr)
        lines = result.stdout.replace(b'\r\n', b'\n').split(b'\n')[:-1]
        self.assertEqual(len(lines), 6000)
        self.assertEqual(sorted(set(lines)), [b'a' * 100, b'b' * 100])

    def test_rejected(self):
        for source, message in [
            ('Main() { PrintErr() }', 'PrintErr expects one argument'),
            ('Main() { PrintErr(vec3(1.0)) }', 'PrintErr takes text, a char, a number or a bool, got vec3'),
            ('PrintErr(int x) { }\nMain() { }', "reserved function 'PrintErr'"),
        ]:
            path, ir = self.root / 'bad.dk', self.root / 'bad.ll'
            path.write_text(source, encoding='utf-8')
            result = subprocess.run([options.compiler, str(path), '-o', str(ir)], capture_output=True, timeout=60)
            self.assertNotEqual(result.returncode, 0, source)
            self.assertIn(message, result.stderr.decode(errors='replace'))


if __name__ == '__main__':
    unittest.main(argv=[__file__] + rest)
