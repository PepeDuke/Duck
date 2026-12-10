"""P.Stopping in Main and in tasks when the process is asked to stop: a stop
request sets the flag, a second one ends the process, and a program that
never reads the flag keeps the default behavior. On Windows the request is
Ctrl+Break; on Linux SIGTERM, SIGINT and SIGHUP."""
import argparse
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time
import unittest

parser = argparse.ArgumentParser()
parser.add_argument('--compiler', required=True)
parser.add_argument('--clang', required=True)
options, rest = parser.parse_known_args()

WINDOWS = sys.platform == 'win32'

MAIN_LOOP = '''Main()
{
    if P.Stopping
        Print("early")
    Print("ready")
    while !P.Stopping
        Sleep(0.005)
    Print("stopped cleanly")
}
'''


class ProcessStopTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix='duck stop ')
        self.root = Path(self.directory.name)

    def tearDown(self):
        self.directory.cleanup()

    def build(self, source):
        path, ir, exe = self.root / 'main.dk', self.root / 'main.ll', self.root / 'main.exe'
        path.write_text(source, encoding='utf-8')
        for command in ([options.compiler, path, '-o', ir], [options.clang, '-O2', '-w', ir, '-o', exe]):
            result = subprocess.run([str(c) for c in command], capture_output=True, timeout=600)
            self.assertEqual(result.returncode, 0, result.stderr.decode(errors='replace'))
        return exe

    def stop(self, exe, requests, request=None, ignored=False):
        # A group of its own, so the break reaches only the program.
        if WINDOWS:
            process = subprocess.Popen([str(exe)], stdout=subprocess.PIPE,
                                       creationflags=subprocess.CREATE_NEW_PROCESS_GROUP)
            request = signal.CTRL_BREAK_EVENT
        else:
            # ignored: start the program with the request ignored, as nohup
            # does for SIGHUP.
            def setup():
                if ignored:
                    signal.signal(request, signal.SIG_IGN)
            process = subprocess.Popen([str(exe)], stdout=subprocess.PIPE, start_new_session=True,
                                       preexec_fn=setup)
            request = request or signal.SIGTERM
        try:
            self.assertEqual(process.stdout.readline().strip(), b'ready')
            time.sleep(0.2)
            for _ in range(requests):
                process.send_signal(request)
                time.sleep(0.3)
            output = process.stdout.read().replace(b'\r\n', b'\n')
            return output, process.wait(10)
        finally:
            if process.poll() is None:
                process.kill()
            process.stdout.close()

    def test_main_loop_stops_cleanly(self):
        exe = self.build(MAIN_LOOP)
        output, code = self.stop(exe, 1)
        self.assertEqual(code, 0)
        self.assertEqual(output, b'stopped cleanly\n')

    def test_tasks_see_the_request(self):
        exe = self.build('''Shared
#{
    int Rounds = 0
}

Main()
{
    worker : P{
        while !P.Stopping
        {
            ${ Shared.Rounds++ }
            Sleep(0.005)
        }
        Print("worker stopped")
    }
    Print("ready")
    while !P.Stopping
        Sleep(0.005)
    worker.Join()
    Print("main stopped")
}
''')
        output, code = self.stop(exe, 1)
        self.assertEqual(code, 0)
        self.assertEqual(output, b'worker stopped\nmain stopped\n')

    def test_second_request_ends_the_process(self):
        # The program reads the flag once, then ignores it.
        exe = self.build('''Main()
{
    if P.Stopping
        Print("early")
    Print("ready")
    while true
        Sleep(0.005)
}
''')
        output, code = self.stop(exe, 2)
        self.assertNotEqual(code, 0)
        self.assertEqual(output, b'')

    @unittest.skipIf(WINDOWS, 'Linux signals')
    def test_every_stop_signal(self):
        exe = self.build(MAIN_LOOP)
        for request in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
            with self.subTest(signal=request.name):
                output, code = self.stop(exe, 1, request)
                self.assertEqual(code, 0)
                self.assertEqual(output, b'stopped cleanly\n')

    @unittest.skipIf(WINDOWS, 'Linux signals')
    def test_ignored_signal_stays_ignored(self):
        # Started under nohup, a server keeps running when the terminal goes.
        exe = self.build('''Main()
{
    if P.Stopping
        Print("early")
    Print("ready")
    Sleep(1.0)
    Print("still here")
}
''')
        output, code = self.stop(exe, 1, signal.SIGHUP, ignored=True)
        self.assertEqual(code, 0)
        self.assertEqual(output, b'still here\n')

    @unittest.skipIf(WINDOWS, 'Linux signals')
    def test_sleep_resumes_after_a_request(self):
        # The handler interrupts nanosleep; Sleep still sleeps its full time.
        exe = self.build('''Main()
{
    if P.Stopping
        Print("early")
    Print("ready")
    a : UtcNow()
    Sleep(1.0)
    b : UtcNow()
    Print(P.Stopping)
    Print(Second(b) != Second(a))
}
''')
        output, code = self.stop(exe, 1)
        self.assertEqual(code, 0)
        self.assertEqual(output, b'1\n1\n')

    def test_program_that_never_asks_keeps_the_default(self):
        exe = self.build('''Main()
{
    Print("ready")
    while true
        Sleep(0.005)
}
''')
        output, code = self.stop(exe, 1)
        self.assertNotEqual(code, 0)


if __name__ == '__main__':
    unittest.main(argv=[__file__] + rest)
