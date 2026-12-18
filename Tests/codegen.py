"""Regression cases for lowering, LLVM workload and the compiler file boundary."""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile
import unittest


parser = argparse.ArgumentParser()
parser.add_argument('--compiler', required=True)
parser.add_argument('--clang', required=True)
args, rest = parser.parse_known_args()


class Compiler(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)

    def invoke(self, *flags, success=True):
        result = subprocess.run([args.compiler, *flags], cwd=self.root, capture_output=True,
                                text=True, timeout=30)
        self.assertEqual(result.returncode, 0 if success else 1, result.stderr)
        return result.stderr

    def compile(self, source, *flags, name='test'):
        (self.root / (name + '.dk')).write_text(source, encoding='utf-8')
        self.invoke(*flags, name + '.dk', '-o', name + '.ll')
        return (self.root / (name + '.ll')).read_text(encoding='utf-8')

    def check(self, expected, *modules):
        for level in ('-O0', '-O2'):
            with self.subTest(level=level):
                exe = self.root / 'program.exe'
                subprocess.run([args.clang, '-Wno-override-module', level, *(modules or ('test.ll',)),
                                '-o', exe], cwd=self.root, timeout=45, check=True)
                result = subprocess.run([exe], cwd=self.root, text=True, capture_output=True, timeout=10)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout, expected)

    def test_guarded_alias_store_has_a_continuation(self):
        self.compile("""Pet { int X = 8 }
Main() {
    a :: Pet()
    Pet* [] xs = {a}
    ?xs[3] = a
    Print(xs[0].X)
    ?xs[0] = null
    Print(xs[0] == null)
    ?xs[0] = a
    a = null
    Print(xs[0] == null)
}""")
        self.check('8\n1\n1\n')

    def test_dispatch_through_imported_second_parent(self):
        self.compile("""Shape {
    int X = 5
    int Get() { return X }
    int Through() { return Get() }
}
int Dispatch(Shape& shape) { return shape.Through() }
""", '--library', '--interface', 'lib.dki', name='lib')
        self.compile("""Other { int Pad = 41 }
Child : Other, Shape {
    int Get() { return Pad + X }
}
Main() {
    Child c()
    Print(Dispatch(c))
    Print(c.Through())
}""", '--import', 'lib.dki')
        self.check('46\n46\n', 'lib.ll', 'test.ll')

    def test_dispatch_layout_does_not_grow_at_every_call(self):
        def methods(n):
            return ('Many {\n    int Value() { return 7 }\n' +
                    ''.join('    int Get%d() { return Value() }\n' % i for i in range(n)) +
                    '}\nint Run(Many& m) { return m.Get0() }\n')
        small = self.compile(methods(64), '--library')
        large = self.compile(methods(256), '--library')
        self.assertLess(len(large), 5 * len(small))
        self.assertEqual(large, self.compile(methods(256), '--library'))
        body = self.compile(methods(256) + 'Main() { Many m()\n Print(Run(m)) }')
        self.assertIn('call i32 @duck.Many.$Value(', body)
        self.check('7\n')

    def test_large_records_and_fixed_arrays(self):
        # The constructed record alone exceeds the default Windows stack.
        entries = ', '.join(str(i) if i % 7 else 'n' for i in range(4096))
        source = """Huge {
    int [600000] Storage
    int Answer = 20
    Huge(int i) {
        Storage[599999] = i
        Answer += 1
    }
}
Base {
    int [90000] Storage
    int Answer = 4
}
Main() {
    Huge h(1234)
    x :: Huge(6543)
    Base b = {Answer: 31}
    Print(h.Storage[599999])
    Print(h.Answer)
    Print(x.Storage[599999])
    Print(b.Answer)
    Print(b.Storage[89999])
    int n = 55
    int [4096] xs = {ENTRIES}
    int [4096] ys = xs
    xs[0] = 100
    Print(ys[0])
    Print(ys[4000])
    xs = ys
    Print(xs[0])
}"""
        ir = self.compile(source.replace('ENTRIES', entries))
        self.assertNotIn('alloca %struct.Huge', ir)
        self.assertNotIn('insertvalue [4096 x i32]', ir)
        self.assertNotIn('load [4096 x i32]', ir)
        self.assertNotIn('store [4096 x i32]', ir)
        self.check('1234\n21\n6543\n31\n0\n55\n4000\n55\n')

    def test_fixed_assignment_reads_old_elements_first(self):
        source = """Main() {
    int [64] a = {INITIAL}
    a = {REVERSED}
    Print(a[0])
    Print(a[63])
}"""
        self.compile(source.replace('INITIAL', ', '.join(map(str, range(64))))
                     .replace('REVERSED', ', '.join('a[%d]' % i for i in reversed(range(64)))))
        self.check('63\n0\n')

    def test_unwind_frees_storage_before_constructor_runs(self):
        ir = self.compile("""Stop #{
    int Now() {
        @end Tick
        return 42
    }
}
Giant {
    int [600000] Storage
    Giant(int n) { Print(n) }
    ~Giant() { Print(999) }
}
Main() {
    [@Tick]
    while true {
        a :: Giant(Stop.Now())
        Print(1)
    }
    [@Tick]
    while true {
        Giant b(Stop.Now())
        Print(2)
    }
    Print(3)
}""")
        # Both allocations must be released on the edge that exits early.
        allocations = re.findall(r'(%\w+) = call ptr @duck\.heap\$alloc\(.*%struct\.Giant,', ir)
        self.assertEqual(len(allocations), 2)
        for allocation in allocations:
            branch = ir.split(allocation + ' = call ptr', 1)[1].split('call void @duck.Giant.', 1)[0]
            self.assertIn('call void @free(ptr ' + allocation + ')', branch)
        self.check('3\n')

    def test_inline_storage_overflow_is_diagnosed(self):
        for source in ('Main() { int [18446744073709551615] a }',
                       'Main() { byte [4294967296][4294967296] a }',
                       'Block { int [65536] Data }\nMain() { Block [281474976710656] blocks }'):
            with self.subTest(source=source):
                (self.root / 'bad.dk').write_text(source)
                message = self.invoke('bad.dk', '-o', 'out.ll', success=False)
                self.assertIn('fixed array storage is too large', message)
                self.assertFalse((self.root / 'out.ll').exists())

    def test_repeated_inline_types_stay_compact(self):
        # A tiny type graph with 2**26 leaves if expanded. No value is
        # instantiated. Checking its traits need only visit each type once.
        types = 'Tree0 { int X }\n' + ''.join(
            'Tree%d { Tree%d A\n Tree%d B }\n' % (i, i-1, i-1) for i in range(1, 27))
        ir = self.compile(types + 'Main() {}')
        self.assertIn('%struct.Tree26 = type', ir)
        self.assertLess(len(ir), 50000)

    def test_only_referenced_record_defaults_are_expanded(self):
        types = 'Tree0 { int X = 37 }\n' + ''.join(
            'Tree%d { Tree%d A\n Tree%d B }\n' % (i, i-1, i-1) for i in range(1, 15))
        ir = self.compile(types + 'Main() { Tree2 t\n Print(t.A.B.X) }')
        self.assertIn('@duck$default.Tree2 =', ir)
        self.assertNotIn('@duck$default.Tree14 =', ir)
        self.assertLess(len(ir), 50000)
        self.check('37\n')

    def test_corrupt_interface_lengths(self):
        (self.root / 'test.dk').write_text('Main() {}')
        huge = '9' * 100
        for suffix in ('-1\n', huge + '\n', '1\n' + huge + ' a\n0\n', '1\n1 a\n-1\n',
                       '1\n1 a\n999999999\n', '1\n1 a\n1\n1 1 255 1\n',
                       '1\n1 a\n1\n4294967296 1 0 1\n'):
            with self.subTest(suffix=suffix):
                (self.root / 'bad.dki').write_bytes(('duck-interface 2\nkey 0 \nfiles ' + suffix).encode())
                message = self.invoke('test.dk', '--import', 'bad.dki', '-o', 'out.ll', success=False)
                self.assertIn('not a valid Duck interface file', message)
                self.assertFalse((self.root / 'out.ll').exists())

    def test_compiler_outputs_cannot_overwrite_inputs_or_each_other(self):
        self.compile('int Id(int n) { return n }', '--library', '--interface', 'lib.dki', name='lib')
        (self.root / 'test.dk').write_text('Main() {}')
        before = {p: p.read_bytes() for p in self.root.iterdir()}
        for flags in (('--interface', 'test.dk', '-o', 'out.ll'),
                      ('--query-facts', './test.dk', '-o', 'out.ll'),
                      ('--import', 'lib.dki', '-o', 'lib.dki'),
                      ('--interface', 'out.ll', '-o', './out.ll')):
            with self.subTest(flags=flags):
                self.invoke('test.dk', *flags, success=False)
                self.assertEqual(before, {p: p.read_bytes() for p in self.root.iterdir()})


if __name__ == '__main__':
    unittest.main(argv=[__file__, *rest])
