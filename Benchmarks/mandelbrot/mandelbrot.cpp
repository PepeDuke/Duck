// mandelbrot (The Computer Language Benchmarks Game, checksum variant): walks
// an n-by-n grid over [-1.5, 0.5] x [-1, 1] and counts the points that stay
// bounded for 50 iterations, instead of writing a bitmap. Scalar
// floating-point with an early-exit loop per pixel.
#include <cstdio>
#include <string>

static int SizeFor(const std::string& preset)
{
    if (preset == "small")
        return 200;
    if (preset == "large")
        return 4000;
    return 800;
}

int main(int argc, char** argv)
{
    std::string preset = "medium";
    if (argc > 1)
        preset = argv[1];
    int n = SizeFor(preset);
    int maxIterations = 50;

    int inside = 0;
    for (int y = 0; y < n; y++)
    {
        double ci = 2.0 * (double)y / (double)n - 1.0;
        for (int x = 0; x < n; x++)
        {
            double cr = 2.0 * (double)x / (double)n - 1.5;
            double zr = 0.0;
            double zi = 0.0;
            double tr = 0.0;
            double ti = 0.0;
            int i = 0;
            while (i < maxIterations && tr + ti <= 4.0)
            {
                zi = 2.0 * zr * zi + ci;
                zr = tr - ti + cr;
                tr = zr * zr;
                ti = zi * zi;
                i++;
            }
            if (tr + ti <= 4.0)
                inside++;
        }
    }
    std::printf("%d\n", inside);
    return 0;
}
