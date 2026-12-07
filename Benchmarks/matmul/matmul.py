# matmul (attractivechaos/plb2): multiplies two generated n-by-n matrices
# with the cache-friendly i-k-j loop order, stored row-major in flat arrays.
# Prints the centre element of the product.
import sys


def size_for(preset):
    if preset == "small":
        return 100
    if preset == "large":
        return 1000
    return 300


def generate(n):
    scale = 1.0 / float(n) / float(n)
    m = []
    for i in range(n):
        for j in range(n):
            m.append(scale * float(i - j) * float(i + j))
    return m


def multiply(n, a, b):
    c = []
    for i in range(n * n):
        c.append(0.0)
    for i in range(n):
        for k in range(n):
            aik = a[i * n + k]
            for j in range(n):
                c[i * n + j] += aik * b[k * n + j]
    return c


def main(args):
    preset = "medium"
    if len(args) > 0:
        preset = args[0]
    n = size_for(preset)
    a = generate(n)
    b = generate(n)
    c = multiply(n, a, b)
    middle = n // 2
    print("%g" % c[middle * n + middle])


main(sys.argv[1:])
