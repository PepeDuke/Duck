# spectral-norm (The Computer Language Benchmarks Game): power method for the
# spectral norm of the infinite matrix A(i, j) = 1 / ((i+j)(i+j+1)/2 + i + 1).
# Tight double loops over flat arrays plus an integer-to-double conversion.
import math
import sys


def size_for(preset):
    if preset == "small":
        return 100
    if preset == "large":
        return 3000
    return 1000


def a(i, j):
    return 1.0 / float((i + j) * (i + j + 1) // 2 + i + 1)


# out = A * v
def multiply_av(n, v, out):
    for i in range(n):
        sum_ = 0.0
        for j in range(n):
            sum_ += a(i, j) * v[j]
        out[i] = sum_


# out = transpose(A) * v
def multiply_atv(n, v, out):
    for i in range(n):
        sum_ = 0.0
        for j in range(n):
            sum_ += a(j, i) * v[j]
        out[i] = sum_


# out = transpose(A) * A * v, using scratch for the middle product
def multiply_atav(n, v, out, scratch):
    multiply_av(n, v, scratch)
    multiply_atv(n, scratch, out)


def main(args):
    preset = "medium"
    if len(args) > 0:
        preset = args[0]
    n = size_for(preset)

    u = []
    v = []
    scratch = []
    for i in range(n):
        u.append(1.0)
        v.append(0.0)
        scratch.append(0.0)

    for iteration in range(10):
        multiply_atav(n, u, v, scratch)
        multiply_atav(n, v, u, scratch)

    vBv = 0.0
    vv = 0.0
    for i in range(n):
        vBv += u[i] * v[i]
        vv += v[i] * v[i]
    print("%g" % math.sqrt(vBv / vv))


main(sys.argv[1:])
