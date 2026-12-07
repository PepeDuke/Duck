// matmul (attractivechaos/plb2): multiplies two generated n-by-n matrices
// with the cache-friendly i-k-j loop order, stored row-major in flat arrays.
// Prints the centre element of the product.
#include <cstdio>
#include <string>
#include <vector>

static int SizeFor(const std::string& preset)
{
    if (preset == "small")
        return 100;
    if (preset == "large")
        return 1000;
    return 300;
}

static std::vector<double> Generate(int n)
{
    double scale = 1.0 / (double)n / (double)n;
    std::vector<double> m;
    for (int i = 0; i < n; i++)
        for (int j = 0; j < n; j++)
            m.push_back(scale * (double)(i - j) * (double)(i + j));
    return m;
}

static std::vector<double> Multiply(int n, std::vector<double>& a, std::vector<double>& b)
{
    std::vector<double> c;
    for (int i = 0; i < n * n; i++)
        c.push_back(0.0);
    for (int i = 0; i < n; i++)
    {
        for (int k = 0; k < n; k++)
        {
            double aik = a[i * n + k];
            for (int j = 0; j < n; j++)
                c[i * n + j] += aik * b[k * n + j];
        }
    }
    return c;
}

int main(int argc, char** argv)
{
    std::string preset = "medium";
    if (argc > 1)
        preset = argv[1];
    int n = SizeFor(preset);
    std::vector<double> a = Generate(n);
    std::vector<double> b = Generate(n);
    std::vector<double> c = Multiply(n, a, b);
    int middle = n / 2;
    std::printf("%g\n", c[middle * n + middle]);
    return 0;
}
