// sieve: Sieve of Eratosthenes, counting the primes up to n. A classic of
// cross-language comparisons; one large bool array with strided writes.
#include <cstdio>
#include <string>
#include <vector>

static int SizeFor(const std::string& preset)
{
    if (preset == "small")
        return 1000000;
    if (preset == "large")
        return 100000000;
    return 10000000;
}

int main(int argc, char** argv)
{
    std::string preset = "medium";
    if (argc > 1)
        preset = argv[1];
    int n = SizeFor(preset);

    // composite[i] is true once i is known not to be prime. A vector of
    // unsigned char keeps one byte per flag, as Duck's bool [] does.
    std::vector<unsigned char> composite;
    for (int i = 0; i <= n; i++)
        composite.push_back(false);

    int count = 0;
    for (int i = 2; i <= n; i++)
    {
        if (!composite[i])
        {
            count++;
            for (long long j = (long long)i * (long long)i; j <= (long long)n; j += (long long)i)
                composite[j] = true;
        }
    }
    std::printf("%d\n", count);
    return 0;
}
