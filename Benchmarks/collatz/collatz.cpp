// collatz: finds the start below n with the longest Collatz sequence
// (n -> n/2 if even, 3n+1 if odd, until 1). Pure 64-bit integer arithmetic
// with unpredictable branches and no memory traffic.
#include <cstdio>
#include <string>

static int SizeFor(const std::string& preset)
{
    if (preset == "small")
        return 100000;
    if (preset == "large")
        return 3000000;
    return 300000;
}

static int ChainLength(long long start)
{
    long long value = start;
    int length = 1;
    while (value != 1)
    {
        if (value % 2 == 0)
            value = value / 2;
        else
            value = 3 * value + 1;
        length++;
    }
    return length;
}

int main(int argc, char** argv)
{
    std::string preset = "medium";
    if (argc > 1)
        preset = argv[1];
    int n = SizeFor(preset);

    int bestStart = 1;
    int bestLength = 1;
    for (int start = 1; start < n; start++)
    {
        int length = ChainLength((long long)start);
        if (length > bestLength)
        {
            bestLength = length;
            bestStart = start;
        }
    }
    std::printf("%d\n", bestStart);
    std::printf("%d\n", bestLength);
    return 0;
}
