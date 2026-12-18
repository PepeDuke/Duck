"""Resource effects across calls, ordered ${ } blocks, and collection size hints."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

parser = argparse.ArgumentParser()
parser.add_argument('--compiler', required=True)
parser.add_argument('--clang', required=True)
options, rest = parser.parse_known_args()

REPOSITORY = Path(__file__).resolve().parent.parent

# Native threads and a one-shot event, started outside Duck's scheduler.
if os.name == 'nt':
    THREADS = '''extern "C" void* CreateThread(void* security, long stack, void* start, void* argument, int flags, void* id)
extern "C" int WaitForSingleObject(void* handle, int milliseconds)
extern "C" int CloseHandle(void* handle)
extern "C" void* CreateEventA(void* security, int manual, int initial, void* label)
extern "C" int SetEvent(void* event)
void* Spawn(void* start, void* argument) { return CreateThread(null, 0, start, argument, 0, null) }
Join(void* thread) {
    WaitForSingleObject(thread, -1)
    CloseHandle(thread)
}
void* MakeEvent() { return CreateEventA(null, 0, 0, null) }
Signal(void* event) { SetEvent(event) }
Await(void* event) {
    WaitForSingleObject(event, -1)
    CloseHandle(event)
}
Race(void* a, void* b) {
    Join(a)
    Join(b)
}
'''
else:
    THREADS = '''extern "C" int pthread_create(long& thread, void* attributes, void* start, void* argument)
extern "C" int pthread_join(long thread, void* result)
extern "C" int eventfd(int initial, int flags)
extern "C" long write(int descriptor, long& value, long size)
extern "C" long read(int descriptor, long& value, long size)
extern "C" int close(int descriptor)
void* Spawn(void* start, void* argument) {
    long thread = 0
    pthread_create(thread, null, start, argument)
    return (void*)thread
}
Join(void* thread) { pthread_join((long)thread, null) }
void* MakeEvent() { return (void*)(long)eventfd(0, 0) }
Signal(void* event) {
    long one = 1
    write((int)(long)event, one, 8)
}
Await(void* event) {
    long value = 0
    read((int)(long)event, value, 8)
    close((int)(long)event)
}
Race(void* a, void* b) {
    Join(a)
    Join(b)
}
'''


class Ordered(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='duck ordered ', ignore_cleanup_errors=True)
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)

    def write(self, source, name='main.dk'):
        path = self.root / name
        path.write_text(source, encoding='utf-8')
        return path

    def duckc(self, *args, success=True):
        result = subprocess.run([options.compiler, *map(str, args)], capture_output=True, timeout=60)
        self.assertEqual(result.returncode == 0, success, result.stderr.decode(errors='replace'))
        return result.stderr.decode(errors='replace')

    def ir(self, source, *flags):
        output = self.root / 'ir.ll'
        self.duckc(*flags, self.write(source), '-o', output)
        return output.read_text(encoding='utf-8')

    def build(self, source, level, *flags):
        ir, exe = self.root / f'main{level}{"".join(flags)}.ll', self.root / f'main{level}{"".join(flags)}.exe'
        self.duckc(*flags, self.write(source), '-o', ir)
        subprocess.run([options.clang, '-Wno-override-module', level, str(ir), '-o', str(exe)], check=True,
                       capture_output=True, timeout=60)
        return exe

    def run_exe(self, exe, workers=None):
        env = dict(os.environ)
        if workers is not None:
            env['DUCK_WORKERS'] = str(workers)
        result = subprocess.run([str(exe)], capture_output=True, timeout=60, env=env)
        return result.returncode, result.stdout.decode().replace('\r\n', '\n')

    def check(self, source, expected):
        """Every schedule of a program must print the same thing."""
        for level in ('-O0', '-O2'):
            for flags in ((), ('--sequential',)):
                exe = self.build(source, level, *flags)
                for workers in (1, 4, None):
                    status, text = self.run_exe(exe, workers)
                    self.assertEqual((status, text), (0, expected), f'{level} {flags} workers={workers}')

    def example(self, path, expected):
        self.check((REPOSITORY / 'Examples' / path).read_text(encoding='utf-8'), expected)

    def rejected(self, source, diagnostic):
        self.assertIn(diagnostic, self.duckc(self.write(source), '-o', self.root / 'x.ll', success=False))

    def entered(self, source):
        return re.findall(r'call i32 @duck\.lock\$enter\(i64 [^,]+, i1 (true|false)\)', self.ir(source))

    # Examples ---------------------------------------------------------------
    def test_thread_inspection(self):
        source = '''Main() {
    int live = 0
    int running = 0
    for i : 1...3 {
        P{
            live = P.ThreadCount
            if live > 1 {
                while P.Thread[0].Status != P.WaitingForJoin {}
            }
            running = P.RunningThreads
        }{}
    }
    Print(live)
    Print(running)
    Print(P.ThreadCount)
    Print(P.ThreadSlots)
    if P.ThreadSlots > 1 { Print(P.Thread[1].Status == P.Idle) }
}'''
        for level in ('-O0', '-O2'):
            exe = self.build(source, level)
            self.assertEqual(self.run_exe(exe, 2), (0, '2\n1\n1\n2\n1\n'))
            self.assertEqual(self.run_exe(exe, 1), (0, '1\n1\n1\n1\n'))
            self.assertEqual(self.run_exe(self.build(source, level, '--sequential'), 2),
                             (0, '1\n1\n1\n1\n'))

    def test_inspection_during_startup_and_automatic_tasks(self):
        source = '''int Observe() {
    int live = P.ThreadCount
    if live > 1 {
        while P.Thread[0].Status != P.WaitingForJoin {}
    }
    return live
}
State #{ int Initial = Init() }
int Init() {
    int count = 0
    P{ count = Observe() }{}
    return count
}
Main() {
    int count = Observe()
    int slots = P.ThreadSlots
    Print(count)
    Print(State.Initial)
}'''
        exe = self.build(source, '-O2')
        self.assertEqual(self.run_exe(exe, 2), (0, '2\n2\n'))
        self.assertEqual(self.run_exe(exe, 1), (0, '1\n1\n'))

    def test_thread_inspection_bounds_and_storage(self):
        for index in (-1, 1):
            exe = self.build(f'Main() {{ Print(P.Thread[{index}].Status) }}', '-O2')
            self.assertNotEqual(self.run_exe(exe, 1)[0], 0)
        self.rejected('Main() { P.Thread[0].Status = 0 }', 'read-only')
        self.rejected('Main() { P.RunningThreads++ }', 'read-only')
        self.check('Stats { int ThreadCount = 7 }\nMain() { Stats P()\n Print(P.ThreadCount) }', '7\n')

    def test_thread_inspection_across_modules(self):
        library = self.write('''int Observe() {
    int count = 0
    P{ count = P.ThreadCount
       if count > 1 {
           while P.Thread[0].Status != P.WaitingForJoin {}
       }
    }{}
    return count
}''', 'observer.dk')
        interface = self.root / 'observer.dki'
        lib_ir, app_ir = self.root / 'observer.ll', self.root / 'app.ll'
        self.duckc('--library', library, '--interface', interface, '-o', lib_ir)
        main = self.write('Main(string [] args) { Print(Observe())\n Print(P.ThreadSlots) }')
        self.duckc('--import', interface, main, '-o', app_ir)
        exe = self.root / 'app.exe'
        subprocess.run([options.clang, '-O2', str(lib_ir), str(app_ir), '-o', str(exe)], check=True,
                       capture_output=True, timeout=60)
        self.assertEqual(self.run_exe(exe, 2), (0, '2\n2\n'))

    def test_thread_inspection_lock_wait(self):
        source = THREADS + '''extern "C" int abs(int n)
int Observer(void* ready) {
    ${ Signal(ready)
       while P.Thread[0].Status != P.WaitingForLock {}
       Print(P.RunningThreads)
       Print(P.ThreadCount) }
    return 0
}
Main() {
    ready : MakeEvent()
    observer : Spawn(&Observer, ready)
    Await(ready)
    ${ abs(1) }
    Join(observer)
    Print(P.Thread[0].Status == P.Running)
}'''
        self.assertEqual(self.run_exe(self.build(source, '-O2'), 2), (0, '0\n1\n1\n'))

    def test_explicit_parallel_branches(self):
        source = (REPOSITORY / 'Examples/Concurrency/11_ParallelBranches.dk').read_text()
        self.assertEqual(self.ir(source).count('call ptr @duck.task$spawn('), 5)
        self.assertNotIn('call ptr @duck.task$spawn(', self.ir(source, '--sequential'))
        self.check(source, '4\n3\n12\n')

    def test_parallel_conflicts_and_unknown_effects(self):
        for source, reason in [
            ('Main() { int x = 0\n P{ x++ }(@ () { x++ }) }', 'P branches 1 and 2'),
            ('Add(int& n) { n++ }\nMain() { int n = 0\n P{ Add(n) }{ Add(n) } }', 'P branches 1 and 2'),
            ('Main() { int x = 0\n func f = @ () { x++ }\n P(f)(f) }', 'P branches 1 and 2'),
            ('F(int& x, int& y) { P{ x++ }{ y++ } }\nMain() {}', 'P branches 1 and 2'),
            ("Main() { int x = 1\n P{ x++ }{ int y = x } }", "conflicting accesses to 'x'"),
            ('Main() { int x = 0\n func f = @ () {}\n f = @ () { x++ }\n P(f){ x++ } }', 'safe for a worker'),
            ('Main() { P{ Print(1) }{} }', 'safe for a worker'),
            ('F(func void() f) { P(f){} }\nMain() {}', 'safe for a worker'),
            ('F(int x) {}\nMain() { P(F){} }', 'zero parameters'),
        ]:
            for flags in ((), ('--sequential',)):
                with self.subTest(source=source, flags=flags):
                    self.assertIn(reason, self.duckc(*flags, self.write(source), '-o', self.root / 'x.ll',
                                                     success=False))

    def test_unsafe_branch_explains_why(self):
        # The diagnostic follows the calls down to the statement to blame.
        for source, parts in [
            ('Log(int x) { Print(x) }\nWork(int x) { Log(x) }\nMain() { P{ Work(1) }{ Work(2) } }',
             ["the branch calls 'Work' at", "note: 'Work' calls 'Log' at", "note: 'Log' prints or reports output"]),
            ('int Work(int x) { string n = "a"\n return x }\nMain() { int a = 0\n P{ a = Work(1) }{} }',
             ["calls 'Work' at", 'which cannot run on a worker', "note: 'Work' declares 'n' as a 'string'",
              'math types']),
            ('extern "C" int abs(int x)\nint Work(int x) { return abs(x) }\nMain() { int a = 0\n P{ a = Work(1) }{} }',
             ["note: 'Work' calls 'abs' at", "note: 'abs' is a native function"]),
            ('Main() { P{ Print(1) }{} }', ['the branch prints or reports output at']),
        ]:
            with self.subTest(source=source):
                message = self.duckc(self.write(source), '-o', self.root / 'x.ll', success=False)
                for part in parts:
                    self.assertIn(part, message)

    def test_parallel_returns_and_ordinary_p_call(self):
        self.check('''int P(int x) { return x + 1 }
int Answer() { return 42 }
Main() {
    int n = 0
    P{ n = P(4)
       return }(Answer)
    func localWork = @ int() { int x = 5
                               return x }
    P(localWork)(localWork)
    Print(n)
}''', '5\n')

    def test_parallel_native_math_values(self):
        # Native math types are plain values: worker-called functions take and
        # return them, and P branches evaluate them without a lock.
        source = '''Body {
    vec3 Position
    quat Orientation
    vec3 Velocity
}
Step(Body& b, float dt) {
    b.Position += Math.Normalize(b.Velocity) * dt
    b.Orientation = b.Orientation * quat(0.0, 0.0, 0.0, 1.0)
}
vec3 Move(vec3 p, vec3 v, float dt) { return p + v * dt }
quat Turn(quat q, quat r) { return r * q }
mat4 Scale(mat4 m, float s) { return m * s }
ivec3 Cell(ivec3 c) { return c + ivec3(1, 1, 1) }
Main() {
    vec3 a
    quat b
    mat4 n
    ivec3 d
    P{ a = Move(vec3(1.0, 2.0, 3.0), vec3(1.0, 0.0, 0.0), 2.0) }{ b = Turn(quat(0.0, 0.0, 0.0, 1.0), quat(0.0, 0.0, 0.0, 1.0)) }{ n = Scale(mat4(1.0), 2.0) }{ d = Cell(ivec3(1, 2, 3)) }
    Body x
    Body y
    x.Velocity = vec3(2.0, 0.0, 0.0)
    y.Velocity = vec3(0.0, 0.0, 3.0)
    P{ Step(x, 1.0) }{ Step(y, 2.0) }
    Print(a)
    Print(b)
    Print(n[1])
    Print(d)
    Print(x.Position)
    Print(y.Position)
}'''
        self.assertEqual(self.ir(source).count('call ptr @duck.task$spawn('), 4)
        self.check(source, '(3, 2, 3)\n(0, 0, 0, 1)\n(0, 2, 0, 0)\n(2, 3, 4)\n(1, 0, 0)\n(0, 0, 2)\n')

    def test_parallel_methods_and_nested_lambdas(self):
        self.check('''Totals {
    int X = 0
    int Y = 0
    AddX() { X++ }
    AddY() { Y++ }
    Both() { P{ AddX() }{ AddY() } }
}
Main() {
    Totals t()
    int delta = 2
    func run = @ () {
        P{ t.X += delta }{ t.Y += delta }
    }
    run()
    t.Both()
    P{ P{ t.X += delta }{} }{ t.Y += delta }
    Print(t.X)
    Print(t.Y)
}''', '5\n5\n')

    def test_parallel_capture_scope_and_repeated_group(self):
        self.check('''Work(int& total) {
    int a = 0
    func increment = @ () { a++ }
    {
        int a = 0
        for i : 1...10 {
            P(increment){ a++ }
        }
        total += a
    }
    total += a
}
Main() { int total = 0
    Work(total)
    Print(total)
}''', '20\n')

    def test_existing_concurrency_examples(self):
        self.example('Concurrency/01_ReadWaitsForWork.dk', '2\n')
        self.example('Concurrency/02_AtomicWithdrawal.dk', '0\n')
        self.example('Concurrency/03_LockIncludesCallees.dk', '2\n3\n')
        self.example('Concurrency/04_OrderedTransfers.dk', '10\n0\n')

    def test_task_examples(self):
        self.example('Concurrency/05_TasksWaitForConflicts.dk', '2500\n2500\n2501\n')
        self.example('Concurrency/06_EffectsThroughReferences.dk', '1\n10000\n20000\n')

    def test_block_examples(self):
        self.example('Concurrency/07_NestedOrderedBlocks.dk', '15\n0\n15\n')
        self.example('Concurrency/08_UnknownEffectsExcludeAll.dk', '42\n6\n')
        self.example('Concurrency/09_ExitsReleaseLocks.dk', '3\n2\n8\n')

    def test_racing_example(self):
        if os.name == 'nt':
            self.example('Concurrency/10_RacingThreads.dk', '40000\n')
            return
        # The example starts Win32 threads; run the same race on POSIX threads.
        source = (REPOSITORY / 'Examples' / 'Concurrency' / '10_RacingThreads.dk').read_text(encoding='utf-8')
        source = re.sub(r'(?m)^extern "C" .*\n', '', source)
        source = source[:source.index('Main()')] + '''Main()
{
    Race(Spawn(&Worker, null), Spawn(&Worker, null))
    Print(Shared.Total)
}
'''
        self.check(THREADS + source, '40000\n')

    def test_size_hint_examples(self):
        self.example('Collections/06_SizeHints.dk', '100\n4950\n3\n1\n')
        self.example('Collections/07_SizeHintsGuideScheduling.dk', '3\n8\n0\n')

    def test_zero_size_hint_rejected(self):
        source = (REPOSITORY / 'Examples/FailureCases/39_ZeroSizeHint.dk').read_text(encoding='utf-8')
        self.rejected(source, 'a size hint needs at least one element')

    # Conflicts --------------------------------------------------------------
    def test_conflicting_tasks_run_in_order(self):
        # Doubling then adding gives a different answer in the other order.
        self.check('''Cell { int Value = 1
    Double(int rounds) { for i : 1...rounds { Value = Value % 1000 + Value % 1000 } }
    Add(int rounds) { for i : 1...rounds { Value += 3 } }
    int Get() { return Value } }
Main() {
    Cell c()
    c.Double(3000)
    c.Add(3000)
    c.Double(3000)
    x : c.Get()
    Print(x)
}''', self.sequential_answer())

    @staticmethod
    def sequential_answer():
        value = 1
        for _ in range(3000):
            value = value % 1000 + value % 1000
        value += 9000
        for _ in range(3000):
            value = value % 1000 + value % 1000
        return f'{value}\n'

    def test_references_map_to_the_caller(self):
        ir = self.ir('''Add(int& n, int c) { for i : 1...c { n++ } }
Main() {
    int a = 0
    int b = 0
    Add(a, 2000)
    Add(b, 2000)
    Add(a, 2000)
    Print(a + b)
}''')
        self.assertGreaterEqual(ir.count('call ptr @duck.task$spawn'), 2)

    def test_static_write_waits(self):
        self.check('''Game #{ int Score = 1 }
Scale(int n) { for i : 1...n { Game.Score = Game.Score * 3 % 1000 } }
Grow(int n) { for i : 1...n { Game.Score = Game.Score + 7 } }
Main() {
    Scale(2500)
    Grow(2500)
    Scale(2500)
    Print(Game.Score)
}''', self.static_answer())

    @staticmethod
    def static_answer():
        score = 1
        for _ in range(2500):
            score = score * 3 % 1000
        score += 7 * 2500
        for _ in range(2500):
            score = score * 3 % 1000
        return f'{score}\n'

    # A static's container name is not storage, so the checks on a reference
    # must stop at the static instead of walking on to it.
    def test_static_by_reference(self):
        self.check('''Game #{ int Score = 1 }
Step(int& n) { n = n + 1 }
Main() {
    Step(Game.Score)
    Print(Game.Score)
}''', '2\n')

    def test_static_record_and_its_field_by_reference(self):
        self.check('''Holder { int Value = 1 }
S #{ Holder H }
Whole(Holder& h) { h.Value = h.Value + 1 }
Part(int& n) { n = n * 10 }
Main() {
    Whole(S.H)
    Part(S.H.Value)
    Print(S.H.Value)
}''', '20\n')

    def test_address_of_static(self):
        self.check('''Game #{ int Score = 1 }
Main() {
    int* p = &Game.Score
    *p = 9
    Print(Game.Score)
}''', '9\n')

    def test_scoped_static_by_reference(self):
        self.check('''Game
#{
    [@Play]
    int Score
}
Step(int& n) { n = n + 1 }
Main() {
    @start Play
    Game.Score = 4
    Step(Game.Score)
    Print(Game.Score)
    @end Play
}''', '5\n')

    def test_constant_static_by_reference_is_rejected(self):
        self.rejected('''Game #{ #int Score = 1 }
Step(int& n) { n = n + 1 }
Main() { Step(Game.Score) }''', 'cannot pass a constant to a mutable reference')

    def test_write_through_static_reference_waits(self):
        # Reordering any of the three calls changes the answer.
        self.check('''Game #{ int Score = 1 }
Add(int& t, int n) { for i : 1...n { t++ } }
Scale(int n) { for i : 1...n { Game.Score = Game.Score * 3 % 1000 } }
Main() {
    Add(Game.Score, 5000)
    Scale(5000)
    Add(Game.Score, 5000)
    Print(Game.Score)
}''', '5001\n')

    def test_unknown_native_effects_are_a_barrier(self):
        ir = self.ir('''extern "C" int _flushall()
Spin(int n) { int t = 0
    for i : 1...n { t += i } }
Main() {
    Spin(5000)
    Spin(5000)
    _flushall()
    Print(1)
}''')
        body = ir[ir.index('define void @duck.Main'):]
        native = body.index('call i32 @_flushall')
        self.assertLess(body.index('call void @duck.task$join'), native)

    def test_task_uses_the_receiver_and_its_table(self):
        self.check('''Base { int N = 0
    Run(int c) { for i : 1...c { N++ } } }
Derived : Base { int M = 0 }
Main() {
    Derived d()
    Derived e()
    d.Run(4000)
    e.Run(4000)
    Print(d.N + e.N)
}''', '8000\n')

    # Ordered blocks ---------------------------------------------------------
    def race(self, setup, body, expected):
        """Runs `body` in a loop on two native threads."""
        self.check(THREADS + setup + '''
int Worker(void* unused) {
    for i : 1...15000 {
        ''' + body + '''
    }
    return 0
}
Main() {
    first : Spawn(&Worker, null)
    second : Spawn(&Worker, null)
    Race(first, second)
    Print(Show())
}''', expected)

    def test_named_blocks_exclude_each_other(self):
        self.race('S #{ int Total = 0 }\nint Show() { return S.Total }',
                  '${ int seen = S.Total\n S.Total = seen + 1 }', '30000\n')

    def test_exclusive_blocks_exclude_each_other(self):
        self.race('Holder { int [2] Slots }\nS #{ Holder H }\nint Show() { return S.H.Slots[1] }',
                  '${ int seen = S.H.Slots[1]\n S.H.Slots[1] = seen + 1 }', '30000\n')

    def test_named_and_exclusive_blocks_exclude_each_other(self):
        # One thread names the static, the other locks through unknown native code.
        self.check(THREADS + '''extern "C" int abs(int v)
S #{ int Total = 0 }
int Named(void* unused) { for i : 1...15000 { ${ int seen = S.Total
    S.Total = seen + 1 } }
    return 0 }
int Blind(void* unused) { for i : 1...15000 { ${ int seen = abs(S.Total)
    S.Total = seen + 1 } }
    return 0 }
Main() {
    a : Spawn(&Named, null)
    b : Spawn(&Blind, null)
    Race(a, b)
    Print(S.Total)
}''', '30000\n')

    def test_locks_are_released_by_every_exit(self):
        self.race('''S #{ int Total = 0 }
int Show() { return S.Total }
int Bump() { ${ S.Total++
    return S.Total } }
int Skip(int n) { for j : 1...2 { ${ if j == 1 { continue }
    if n < 0 { break }
    S.Total++ } }
    return 0 }''', 'Bump()\nSkip(1)', '60000\n')

    def test_callee_locks_are_part_of_the_block(self):
        self.race('''S #{ int Total = 0 }
Step() { int seen = S.Total
    S.Total = seen + 1 }
int Show() { return S.Total }''', '${ Step() }', '30000\n')

    def test_block_through_a_reference_locks_the_object(self):
        ir = self.ir('''Cell { int N = 0 }
Touch(Cell& c) { ${ c.N++ } }
Main() { Cell c()
    Touch(c)
    Print(c.N) }''')
        touch = ir[ir.index('define void @duck.Touch'):]
        self.assertRegex(touch, r'(?s)getelementptr %struct\.Cell, ptr %arg0.*?call i64 @duck\.lock\$bit\(.*?lock\$enter')

    def test_block_with_only_private_locals_takes_no_lock(self):
        self.assertEqual(self.entered('Main() { ${ int a = 1\n Print(a) } }'), [])

    def test_named_block_is_not_exclusive(self):
        self.assertEqual(self.entered('S #{ int T }\nMain() { ${ S.T = 1 }\n Print(S.T) }'), ['false'])

    def test_unknown_callee_is_exclusive(self):
        self.assertEqual(self.entered('extern "C" int abs(int v)\nMain() { ${ Print(abs(-1)) } }'), ['true'])

    def test_overridable_call_is_exclusive(self):
        self.assertEqual(self.entered('''Animal { int N
    Speak() { N++ }
    Say() { ${ Speak() } } }
Cat : Animal { Speak() { N += 2 } }
Main() { Cat c()
    c.Say()
    Print(c.N) }'''), ['true'])

    def test_lambda_body_block_is_exclusive(self):
        self.check('''S #{ int T }
Main() {
    f : @ int(int n) { ${ S.T += n
        return S.T } }
    Print(f(2))
    Print(f(3))
}''', '2\n5\n')

    def test_callee_lock_on_block_local_is_exclusive(self):
        self.assertEqual(self.entered('''Cell { int N
    Bump() { ${ N++ } } }
Main() { ${ Cell c()
    c.Bump()
    Print(c.N) } }''').count('true'), 1)

    def test_nested_exclusive_callee_makes_the_block_exclusive(self):
        self.assertEqual(self.entered('''Holder { int [2] A }
S #{ int T
    Holder H }
Touch() { ${ S.H.A[0] = 1 } }
Main() { ${ S.T = 1
    Touch() }
    Print(S.T + S.H.A[0]) }''')[-1], 'true')

    def test_block_contains_no_tasks(self):
        ir = self.ir('''Spin(int n) { int t = 0
    for i : 1...n { t += i } }
Main() { ${ Spin(5000)
    Spin(5000)
    Print(1) } }''')
        self.assertNotIn('call ptr @duck.task$spawn', ir)

    def test_tasks_started_under_a_lock_run_inline(self):
        # Left is a callee of the block; if its task waited for a worker that
        # needs the same lock, this would hang.
        self.check('''S #{ int T = 0 }
Spin(int n) { ${ for i : 1...n { S.T += 1 } } }
Left(int n) { Spin(n)
    Spin(n)
    Print(S.T) }
Main() { ${ Left(5000) }
    Print(S.T) }''', '10000\n10000\n')

    def test_earlier_conflicting_task_finishes_before_entry(self):
        self.check('''S #{ int T = 1 }
Spin(int n) { for i : 1...n { S.T = S.T * 2 % 1000 } }
Main() {
    Spin(4000)
    int unrelated = 1
    ${ S.T += 1 }
    Print(S.T + unrelated - 1)
}''', f'{self.doubled(1, 4000) + 1}\n')

    @staticmethod
    def doubled(value, rounds):
        for _ in range(rounds):
            value = value * 2 % 1000
        return value

    def test_ordered_block_at_compile_time(self):
        self.check('''int Twice(int n) { ${ return n * 2 } }
Main() { int value = #Twice(21)
    Print(value) }''', '42\n')

    def test_dollar_needs_a_block(self):
        self.duckc(self.write('Main() { $ 5 }'), '-o', self.root / 'x.ll', success=False)

    # Size hints -------------------------------------------------------------
    def test_hints_do_not_change_the_type(self):
        self.check('''int Len(int []& a) { return (int)a.Len }
Box { int [4*] Items }
Main() {
    int [1*] a = {1, 2, 3}
    Box b
    b.Items += 9
    b.Items += 8
    Print(Len(a))
    Print(Len(b.Items))
    a = {4}
    Print(a[0])
}''', '3\n2\n4\n')

    def test_hint_cannot_be_mixed_with_a_grid(self):
        self.rejected('Main() { int [*][-] g\n Print(1) }', 'cannot be mixed')

    def test_hint_must_be_a_decimal_literal(self):
        self.rejected('Main() { int [0x10*] g\n Print(1) }', 'size hint must be a decimal integer literal')

    def test_small_hint_stays_on_the_caller(self):
        source = '''int Sum(int []& a) { int t = 0
    for v : a { t += v }
    return t }
Main() {
    int [HINT] a
    x : Sum(a)
    y : Sum(a)
    Print(x + y)
}'''
        self.assertNotIn('call ptr @duck.task$spawn', self.ir(source.replace('HINT', '4*')))
        self.assertIn('call ptr @duck.task$spawn', self.ir(source.replace('HINT', '*')))
        self.assertIn('call ptr @duck.task$spawn', self.ir(source.replace('HINT', '5000*')))

    def test_tasks_example(self):
        self.example('Concurrency/12_Tasks.dk', '1\n1\n0\n3\n1\n')

    def test_tasks_end_with_their_owner(self):
        self.check('''Log #{ int Stopped = 0 }
Spin() {
    while !P.Stopping { }
    ${ Log.Stopped++ }
}
task Make() {
    made : P{ Spin() }
    return made
}
Holder { task Inner }
End(task& t) {
    t.Stop()
    t.Join()
}
Main() {
    {
        scoped : P{ Spin() }
    }
    ${ Print(Log.Stopped) }
    moved : Make()
    End(moved)
    ${ Print(Log.Stopped) }
    {
        Holder h
        h.Inner = P{ Spin() }
    }
    ${ Print(Log.Stopped) }
    task again
    again = P{ Spin() }
    again = P{ Spin() }
    ${ Print(Log.Stopped) }
    task none
    Print(none.Done)
    none.Join()
}''', '1\n2\n3\n4\n1\n')

    def test_tasks_run_even_with_one_worker(self):
        # A task never runs inline: Main waits on it, so inline would hang.
        source = '''Flag #{ int Seen = 0 }
Main() {
    t : P{ ${ Flag.Seen = 1 } }
    int seen = 0
    while seen == 0 { ${ seen = Flag.Seen } }
    Print(seen)
}'''
        self.check(source, '1\n')
        ir = self.ir(source)
        self.assertIn('call ptr @duck.detached$start(', ir)
        self.assertNotIn('@duck.task$spawn(ptr @duck$detached', ir)

    def test_task_captures_example(self):
        self.example('Concurrency/13_TaskCaptures.dk', '28\n6\n1\n7\n')

    def test_task_captures_are_copies(self):
        # The copy is taken at the start: later writes by the caller are not seen,
        # and a local only a task captures needs no shared box.
        source = '''S #{ int Seen = 0 }
Main() {
    int x = 1
    string s = "a" + "b"
    t : P{
        ${ S.Seen = x }
        Print(s)
    }
    x = 5
    s = "changed"
    t.Join()
    ${ Print(S.Seen) }
}'''
        self.check(source, 'ab\n1\n')
        ir = self.ir(source)
        self.assertIn('call ptr @duck.text.own(', ir)

    def test_atomic_statics_example(self):
        self.example('Concurrency/14_AtomicStatics.dk', '40000\n1\n2.5\n')

    def test_shared_word_statics_are_atomic(self):
        # One touch per statement everywhere: every access becomes atomic,
        # including those inside ${ }. Updates use atomicrmw or compare-and-swap.
        source = '''S #{ int N = 0
    bool Stop = false
    float F = 0.0 }
Main() {
    t : P{
        while !S.Stop { S.N += 1 }
        S.F -= 0.5
    }
    ${ S.N = 0 }
    S.Stop = true
    t.Join()
    Print(S.F)
}'''
        self.check(source, '-0.5\n')
        ir = self.ir(source)
        self.assertIn('atomicrmw add ptr @duck$static.S.N, i32 1 seq_cst', ir)
        self.assertIn('cmpxchg ptr @duck$static.S.F, i32', ir)
        self.assertIn('store atomic i32 0, ptr @duck$static.S.N seq_cst', ir)
        self.assertIn('load atomic i8, ptr @duck$static.S.Stop seq_cst', ir)
        self.assertNotRegex(ir, r'(load|store) (i32|i1|float)[^\n]*ptr @duck\$static\.S\.(N|Stop|F)\n')

    def test_unshared_statics_stay_plain(self):
        ir = self.ir('S #{ int N = 0 }\nMain() { t : P{ S.N += 1 } }')
        self.assertNotIn('atomic i32, ptr @duck$static.S.N', ir)
        self.assertNotIn('cmpxchg ptr @duck$static', ir)
        self.assertNotIn('atomicrmw add ptr @duck$static', ir)

    def test_channels_example(self):
        self.example('Concurrency/15_Channels.dk',
                     'loaded level1\nloaded level2\nloaded level3\n3\n0\n1\n')

    def test_stopping_wakes_a_waiting_take(self):
        self.check('''C #{ int channel Jobs
    int channel Out }
Main() {
    t : P{
        int job
        while C.Jobs.Take(job) { C.Out += job }
        C.Out += -1
    }
    C.Jobs.Send(5)
    int seen = 0
    C.Out.Take(seen)
    Print(seen)
    t.Stop()
    t.Join()
    C.Out.Take(seen)
    Print(seen)
}''', '5\n-1\n')

    def test_channels_free_what_they_hold(self):
        # A local or field channel is freed with its elements; static ones live on.
        self.check('''Box { string channel Lines }
Fill(string channel& c, int n) {
    for i : 1...n
        c += "line" + "!"
}
Main() {
    for round : 1...200 {
        string channel local
        Fill(local, 50)
        Box box
        Fill(box.Lines, 50)
        string first
        box.Lines.TryTake(first)
        if round == 200
            Print(first)
        Print(null)
    }
    Print(1)
}''', 'line!\n1\n')

    def test_channel_diagnostics(self):
        for source, reason in [
            ('Main() { int channel a\n b : a }', "cannot copy channel 'a'"),
            ('F(int channel c) {}\nMain() {}', 'by reference (&): a channel is move-only'),
            ('Main() { int channel a\n Print(a) }', "cannot copy channel 'a'"),
            ('Main() { int channel a\n int channel b\n a = b }', 'cannot be replaced'),
            ('Main() { int [] channel a }', 'arrays of collections are not supported'),
            ('Main() { func void() channel a }', 'a channel cannot hold'),
            ('Item { int V }\nMain() { Item* channel a }', 'a channel cannot hold'),
            ('R { string S }\nMain() { R channel a\n R r\n a += r }', 'its elements cross threads by value'),
            ('Main() { int channel a\n a.Wait() }', "channel has no method 'Wait'"),
            ('Main() { int channel a\n Print(a.Len) }', "channel has no member 'Len'"),
            ('Main() { int channel a\n float f = 0.0\n a.Take(f) }', 'Take requires a int variable'),
            ('Main() { int channel a\n a.TryTake(3) }', 'requires a variable'),
        ]:
            with self.subTest(source=source):
                self.rejected(source, reason)

    def test_static_channels_need_no_locks(self):
        self.duckc(self.write('''C #{ int channel Jobs }
Main() {
    t : P{ C.Jobs += 1 }
    int n
    C.Jobs.Take(n)
    Print(C.Jobs.Count)
}'''), '-o', self.root / 'x.ll')

    def test_move_in_example(self):
        self.example('Concurrency/16_TaskMoveIn.dk', '0\n1\n1\n15\n12\n')

    def test_moved_owner_must_not_be_aliased(self):
        source = '''Item { int V = 4 }
Main() {
    a :: Item()
    ALIAS
    t : P[::a]{ Print(a.V) }
    t.Join()
    Print(a == null)
}'''
        # An alias that has gone away leaves the owner free to move.
        self.check(source.replace('ALIAS', '{\n seen : a\n Print(seen.V) }'), '4\n4\n1\n')
        exe = self.build(source.replace('ALIAS', 'kept : a'), '-O0')
        status, text = self.run_exe(exe)
        self.assertNotEqual(status, 0)
        self.assertEqual(text, '')

    def test_moved_handles_and_unused_moves(self):
        # A moved channel or task handle belongs to the task; a moved local the
        # body never names still leaves the caller and is freed by the task.
        self.check('''Out #{ int channel Done }
Main() {
    int channel jobs
    jobs += 3
    jobs += 4
    int [] unused = {1, 2}
    worker : P{ while !P.Stopping { } }
    t : P[::jobs, ::worker, ::unused]{
        int n
        int total = 0
        while jobs.TryTake(n) { total += n }
        worker.Stop()
        worker.Join()
        Out.Done += total
    }
    Print(jobs.Count)
    Print(worker.Done)
    Print(unused.Len)
    int total = 0
    Out.Done.Take(total)
    Print(total)
}''', '0\n1\n0\n7\n')

    def test_move_in_diagnostics(self):
        for source, reason in [
            ('Main() { string [] s\n t : P[::s]{ Print(s.Len) } }', "cannot move 's' (string [])"),
            ('Item { string S }\nMain() { a :: Item()\n t : P[::a]{ } }', "cannot move 'a'"),
            ('Item { Item* Next }\nMain() { a :: Item()\n t : P[::a]{ } }', "cannot move 'a'"),
            ('Main() { int n = 1\n t : P[::n]{ } }', "cannot move 'n' (int)"),
            ('F(int []& xs) { t : P[::xs]{ } }\nMain() {}', "cannot move the reference parameter 'xs'"),
            ('Main() { int [] xs\n t : P[::xs, ::xs]{ } }', "'xs' is moved into this task twice"),
            ('Main() { t : P[::nothing]{ } }', "'nothing' is not one"),
            ('Main() { #int n = 1\n t : P[::n]{ } }', "cannot move constant 'n'"),
        ]:
            with self.subTest(source=source):
                self.rejected(source, reason)

    def test_task_locks_are_named(self):
        source = '''S #{ int N = 0 }
Main() {
    t : P{
        while !P.Stopping { ${ S.N++ } }
    }
    ${ S.N = 2 }
}'''
        self.assertEqual(self.entered(source), ['false', 'false'])

    def test_task_diagnostics(self):
        for source, reason in [
            ('Main() { int x = 1\n t : P{ x = 2 } }', "this task has its own copy of 'x'"),
            ('Main() { int x = 1\n t : P{ x++ } }', "this task has its own copy of 'x'"),
            ('Main() { int [] xs\n t : P{ Print(xs.Len) } }', "cannot be copied to another thread"),
            ('Item { int V }\nMain() { a :: Item()\n t : P{ Print(a.V) } }', "refers to a heap object"),
            ('F(int& n) { t : P{ Print(n) } }\nMain() {}', "cannot use the reference parameter 'n'"),
            ('C { int V\n Go() { t : P{ Print(V) } } }\nMain() {}', 'cannot use this or its fields'),
            ('Main() { a : P{}\n b : a }', "cannot copy task 'a'"),
            ('F(task t) {}\nMain() {}', 'must take its task by reference (task&)'),
            ('Main() { a : P{}\n a.Wait() }', "task has no method 'Wait'"),
            ('Main() { a : P{}\n Print(a.Running) }', "task has no member 'Running'"),
            ('Main() { t : P{}{} }', 'has one body'),
            ('S #{ int N }\nMain() { t : P{ S.N = S.N + 1 }\n S.N = 5 }', "this task uses static 'S.N' outside ${ }"),
            ('S #{ int N }\nMain() { t : P{ S.N = S.N + 1 }\n ${ S.N = 5 } }', "this task uses static 'S.N' outside ${ }"),
            ('S #{ int N }\nMain() { t : P{ ${ S.N++ } }\n S.N = S.N * 2 }', "main.dk:2) uses static 'S.N' outside ${ }"),
            ('S #{ int N }\nBump() { S.N = S.N + 1 }\nMain() { t : P{ Bump() }\n Bump() }', "main.dk:2) uses it too"),
            ('S #{ int N }\nMain() { a : P{ S.N++ }\n b : P{ S.N = S.N - 1 } }', 'both use static'),
            ('S #{ vec3 V }\nMain() { t : P{ S.V = vec3(1.0, 2.0, 3.0) }\n Print(S.V.X) }', "uses static 'S.V' outside ${ }"),
            ('S #{ int N }\nAdd(int& n) { n++ }\nMain() { t : P{ S.N++ }\n Add(S.N) }', "uses static 'S.N' outside ${ }"),
            ('S #{ int N }\nMain() { t : P{ S.N = S.N + 1 }\n S.N = 5 }', 'x += 1 rather than x = x + 1'),
        ]:
            with self.subTest(source=source):
                self.rejected(source, reason)

    def test_task_statics_owned_or_locked(self):
        for source in [
            'S #{ int N }\nSpin() { while !P.Stopping { S.N++ } }\nMain() { t : P{ Spin() } }',
            'S #{ int N }\nMain() { t : P{ ${ S.N++ } }\n ${ S.N = 5 } }',
            'S #{ #int Limit = 3\n int N }\nMain() { t : P{ ${ S.N = S.Limit } }\n Print(S.Limit) }',
            'Main() { int task = 3\n Print(task) }',
        ]:
            with self.subTest(source=source):
                self.duckc(self.write(source), '-o', self.root / 'x.ll')


if __name__ == '__main__':
    unittest.main(argv=['ordered', *rest])
