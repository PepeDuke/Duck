// fannkuch-redux (The Computer Language Benchmarks Game): for every
// permutation of 1..n, count the prefix reversals ("pancake flips") needed to
// bring 1 to the front. Prints a checksum and the maximum flip count.
// Small integer arrays, data-dependent branches and loops.
#include <cstdio>
#include <string>
#include <vector>

static int SizeFor(const std::string& preset)
{
    if (preset == "small")
        return 8;
    if (preset == "large")
        return 11;
    return 10;
}

static void Fannkuch(int n)
{
    std::vector<int> perm;
    std::vector<int> perm1;
    std::vector<int> count;
    for (int i = 0; i < n; i++)
    {
        perm.push_back(0);
        perm1.push_back(i);
        count.push_back(0);
    }

    int maxFlips = 0;
    int checksum = 0;
    int permCount = 0;
    int r = n;
    while (true)
    {
        while (r != 1)
        {
            count[r - 1] = r;
            r--;
        }

        for (int i = 0; i < n; i++)
            perm[i] = perm1[i];

        int flips = 0;
        int k = perm[0];
        while (k != 0)
        {
            int i = 0;
            int j = k;
            while (i < j)
            {
                int t = perm[i];
                perm[i] = perm[j];
                perm[j] = t;
                i++;
                j--;
            }
            flips++;
            k = perm[0];
        }

        if (flips > maxFlips)
            maxFlips = flips;
        if (permCount % 2 == 0)
            checksum += flips;
        else
            checksum -= flips;

        // Advance to the next permutation in the counting order.
        while (true)
        {
            if (r == n)
            {
                std::printf("%d\n", checksum);
                std::printf("%d\n", maxFlips);
                return;
            }
            int perm0 = perm1[0];
            for (int i = 0; i < r; i++)
                perm1[i] = perm1[i + 1];
            perm1[r] = perm0;
            count[r] -= 1;
            if (count[r] > 0)
                break;
            r++;
        }
        permCount++;
    }
}

int main(int argc, char** argv)
{
    std::string preset = "medium";
    if (argc > 1)
        preset = argv[1];
    Fannkuch(SizeFor(preset));
    return 0;
}
