# mandelbrot (The Computer Language Benchmarks Game, checksum variant): walks
# an n-by-n grid over [-1.5, 0.5] x [-1, 1] and counts the points that stay
# bounded for 50 iterations, instead of writing a bitmap. Scalar
# floating-point with an early-exit loop per pixel.
import sys


def size_for(preset):
    if preset == "small":
        return 200
    if preset == "large":
        return 4000
    return 800


def main(args):
    preset = "medium"
    if len(args) > 0:
        preset = args[0]
    n = size_for(preset)
    max_iterations = 50

    inside = 0
    for y in range(n):
        ci = 2.0 * float(y) / float(n) - 1.0
        for x in range(n):
            cr = 2.0 * float(x) / float(n) - 1.5
            zr = 0.0
            zi = 0.0
            tr = 0.0
            ti = 0.0
            i = 0
            while i < max_iterations and tr + ti <= 4.0:
                zi = 2.0 * zr * zi + ci
                zr = tr - ti + cr
                tr = zr * zr
                ti = zi * zi
                i += 1
            if tr + ti <= 4.0:
                inside += 1
    print(inside)


main(sys.argv[1:])
