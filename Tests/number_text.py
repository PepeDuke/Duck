"""(string)n and (name)n for integers, floats and doubles.

Floats must give the fewest digits that read back as the same value, laid out
like JavaScript's Number.prototype.toString. The reference below computes that
in Python with exact rational arithmetic and compares thousands of values,
random bit patterns included, at -O0 and -O2.
"""
import argparse
from fractions import Fraction
import os
from pathlib import Path
import random
import struct
import subprocess
import tempfile
import unittest

parser = argparse.ArgumentParser()
parser.add_argument('--compiler', required=True)
parser.add_argument('--clang', required=True)
options, rest = parser.parse_known_args()


def float_of(bits):
    return struct.unpack('<f', struct.pack('<I', bits))[0]


def double_of(bits):
    return struct.unpack('<d', struct.pack('<Q', bits))[0]


def reads_back_as_float(text, bits):
    """True when the decimal text rounds to the float with these bits."""
    value = Fraction(text)
    exact = Fraction(float_of(bits))
    magnitude = bits & 0x7FFFFFFF
    below = Fraction(float_of(magnitude - 1)) if magnitude else -Fraction(float_of(1))
    # Past the largest float the next step would be one more ulp.
    above = Fraction(float_of(magnitude + 1)) if magnitude + 1 < 0x7F800000 else 2 * exact - below
    if bits >> 31:
        below, above = -above, -below
    low, high = (below + exact) / 2, (exact + above) / 2
    if low < value < high:
        return True
    return value in (low, high) and bits % 2 == 0


def shortest(value, single, bits):
    """Digits and decimal exponent of the shortest text that reads back."""
    for precision in range(1, 18):
        text = '%.*e' % (precision - 1, abs(value))
        if (reads_back_as_float(text, bits & 0x7FFFFFFF) if single else float(text) == abs(value)):
            break
    mantissa, exponent = text.split('e')
    return mantissa.replace('.', ''), int(exponent)


def expected(value, single, bits):
    if value != value:
        return 'nan'
    negative = struct.pack('<d', value)[7] & 0x80
    sign = '-' if negative else ''
    if value in (float('inf'), float('-inf')):
        return sign + 'inf'
    digits, e = shortest(value, single, bits)
    n = len(digits)
    if e >= 21 or e <= -7:
        body = digits[0] + ('.' + digits[1:] if n > 1 else '') + 'e' + ('-' if e < 0 else '+') + str(abs(e))
    elif e >= n - 1:
        body = digits + '0' * (e - n + 1)
    elif e >= 0:
        body = digits[:e + 1] + '.' + digits[e + 1:]
    else:
        body = '0.' + '0' * (-e - 1) + digits
    return sign + body


class NumberTextTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix='duck number text ')
        self.root = Path(self.directory.name)

    def tearDown(self):
        self.directory.cleanup()

    def command(self, *arguments):
        result = subprocess.run([str(a) for a in arguments], capture_output=True, timeout=600)
        if result.returncode:
            self.fail(f'{arguments[0]} failed:\n{result.stdout.decode(errors="replace")}\n'
                      f'{result.stderr.decode(errors="replace")}')
        return result

    def run_source(self, source, expected_lines):
        path, ir = self.root / 'main.dk', self.root / 'main.ll'
        path.write_text(source, encoding='utf-8')
        self.command(options.compiler, path, '-o', ir)
        for level in ('-O0', '-O2'):
            exe = self.root / 'test.exe'
            self.command(options.clang, level, '-w', ir, '-o', exe)
            output = self.command(exe).stdout.decode('utf-8').replace('\r\n', '\n').split('\n')[:-1]
            self.assertEqual(len(output), len(expected_lines), level)
            for i, (got, want) in enumerate(zip(output, expected_lines)):
                self.assertEqual(got, want, f'{level}, line {i + 1}')

    def reject(self, source, message):
        path, ir = self.root / 'bad.dk', self.root / 'bad.ll'
        path.write_text(source, encoding='utf-8')
        result = subprocess.run([options.compiler, str(path), '-o', str(ir)], capture_output=True, timeout=600)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(message, result.stderr.decode('utf-8', errors='replace'))

    def test_integers(self):
        cases = [('(int8)-128', '-128'), ('(uint8)255', '255'), ('(short)-32768', '-32768'),
                 ('(uint16)65535', '65535'), ('(int)-2147483648', '-2147483648'),
                 ('(uint32)4294967295', '4294967295'), ('(long)-9223372036854775807 - (long)1', '-9223372036854775808'),
                 ('(uint64)18446744073709551615', '18446744073709551615'), ('0', '0'), ('7', '7')]
        body = ''.join(f'    Print((string)({c}))\n    Print((name)({c}))\n' for c, _ in cases)
        self.run_source('Main()\n{\n' + body + '}\n', [t for _, t in cases for _ in range(2)])

    def test_text_joins(self):
        self.run_source('''Main()
{
    int hits = 3
    float ratio = 0.75
    string line = "hits " + (string)hits + ", ratio " + (string)ratio
    Print(line)
    name tag = (name)hits + (name)"/" + (name)ratio
    Print(tag)
}
''', ['hits 3, ratio 0.75', '3/0.75'])

    def check_bits(self, singles, doubles):
        lines, want = [], []
        for bits in singles:
            lines.append(f'    Print((string)FloatFromBits((uint32){bits}))')
            want.append(expected(float_of(bits), True, bits))
        for bits in doubles:
            lines.append(f'    Print((name)DoubleFromBits((uint64){bits}))')
            want.append(expected(double_of(bits), False, bits))
        self.run_source('Main()\n{\n' + '\n'.join(lines) + '\n}\n', want)

    def test_special_and_boundary_values(self):
        singles = [0, 0x80000000, 0x7F800000, 0xFF800000, 0x7FC00000, 1, 0x007FFFFF, 0x00800000,
                   0x7F7FFFFF, 0x3F800000, 0x3DCCCCCD, 0x3EAAAAAB, 0x4B800000, 0x5F800000, 0x60AD78EC,
                   0x358637BD, 0x33D6BF95, 0x49742400, 0x4CBEBC20]
        doubles = [0, 1 << 63, 0x7FF0000000000000, 0xFFF0000000000000, 0x7FF8000000000000, 1,
                   0x000FFFFFFFFFFFFF, 0x0010000000000000, 0x7FEFFFFFFFFFFFFF, 0x3FF0000000000000,
                   0x3FB999999999999A, 0x3FD5555555555555, 0x4430000000000000, 0x444B1AE4D6E2EF50,
                   0x444B1AE4D6E2EF4F, 0x3EB4F8B588E368F1, 0x3E841B2B4B5D9A35, 0x3EC0C6F7A0B5ED8D,
                   0x4415AF1D78B58C40, 0x43ABC16D674EC800]
        self.check_bits(singles, doubles)

    def test_random_values(self):
        rng = random.Random(20261208)
        singles = [rng.getrandbits(32) for _ in range(1500)]
        doubles = [rng.getrandbits(64) for _ in range(1500)]
        # Ordinary magnitudes too, where the plain layout is used.
        singles += [struct.unpack('<I', struct.pack('<f', rng.uniform(-1e6, 1e6) * 10 ** rng.randint(-8, 8)))[0]
                    for _ in range(1000)]
        doubles += [struct.unpack('<Q', struct.pack('<d', rng.uniform(-1e6, 1e6) * 10 ** rng.randint(-12, 12)))[0]
                    for _ in range(1000)]
        self.check_bits(singles, doubles)

    def test_rejected(self):
        self.reject('Main() { Print((string)true) }', 'casts currently require')
        self.reject('Main() { i16 v = 1\n Print((string)v) }', 'only integers up to 64 bits')


if __name__ == '__main__':
    unittest.main(argv=[__file__] + rest)
