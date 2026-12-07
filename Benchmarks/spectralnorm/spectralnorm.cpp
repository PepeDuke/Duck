// spectral-norm (The Computer Language Benchmarks Game): power method for the
// spectral norm of the infinite matrix A(i, j) = 1 / ((i+j)(i+j+1)/2 + i + 1).
// Tight double loops over flat arrays plus an integer-to-double conversion.
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

static int SizeFor(const std::string& preset)
{
    if (preset == "small")
        return 100;
    if (preset == "large")
        return 3000;
    return 1000;
}

static double A(int i, int j)
{
    return 1.0 / (double)((i + j) * (i + j + 1) / 2 + i + 1);
}

// out = A * v
static void MultiplyAv(int n, std::vector<double>& v, std::vector<double>& out)
{
    for (int i = 0; i < n; i++)
    {
        double sum = 0.0;
        for (int j = 0; j < n; j++)
            sum += A(i, j) * v[j];
        out[i] = sum;
    }
}

// out = transpose(A) * v
static void MultiplyAtv(int n, std::vector<double>& v, std::vector<double>& out)
{
    for (int i = 0; i < n; i++)
    {
        double sum = 0.0;
        for (int j = 0; j < n; j++)
            sum += A(j, i) * v[j];
        out[i] = sum;
    }
}

// out = transpose(A) * A * v, using scratch for the middle product
static void MultiplyAtAv(int n, std::vector<double>& v, std::vector<double>& out, std::vector<double>& scratch)
{
    MultiplyAv(n, v, scratch);
    MultiplyAtv(n, scratch, out);
}

int main(int argc, char** argv)
{
    std::string preset = "medium";
    if (argc > 1)
        preset = argv[1];
    int n = SizeFor(preset);

    std::vector<double> u;
    std::vector<double> v;
    std::vector<double> scratch;
    for (int i = 0; i < n; i++)
    {
        u.push_back(1.0);
        v.push_back(0.0);
        scratch.push_back(0.0);
    }

    for (int iteration = 0; iteration < 10; iteration++)
    {
        MultiplyAtAv(n, u, v, scratch);
        MultiplyAtAv(n, v, u, scratch);
    }

    double vBv = 0.0;
    double vv = 0.0;
    for (int i = 0; i < n; i++)
    {
        vBv += u[i] * v[i];
        vv += v[i] * v[i];
    }
    std::printf("%g\n", std::sqrt(vBv / vv));
    return 0;
}
