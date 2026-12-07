// nqueen (attractivechaos/plb2): counts every placement of n non-attacking
// queens on an n-by-n board with a recursive bitmask search. Integer bit
// operations, recursion and branches.
#include <cstdio>
#include <string>

static int SizeFor(const std::string& preset)
{
    if (preset == "small")
        return 8;
    if (preset == "large")
        return 14;
    return 12;
}

// columns, left and right hold the squares of this row already attacked
// along columns and the two diagonals.
static int Solve(int n, int row, int columns, int left, int right)
{
    if (row == n)
        return 1;
    int count = 0;
    int all = (1 << n) - 1;
    int free = ~(columns | left | right) & all;
    while (free != 0)
    {
        int bit = free & -free;
        free = free ^ bit;
        count += Solve(n, row + 1, columns | bit, ((left | bit) << 1) & all, (right | bit) >> 1);
    }
    return count;
}

int main(int argc, char** argv)
{
    std::string preset = "medium";
    if (argc > 1)
        preset = argv[1];
    int n = SizeFor(preset);
    std::printf("%d\n", Solve(n, 0, 0, 0, 0));
    return 0;
}
