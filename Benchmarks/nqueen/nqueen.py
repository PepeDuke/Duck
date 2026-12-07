# nqueen (attractivechaos/plb2): counts every placement of n non-attacking
# queens on an n-by-n board with a recursive bitmask search. Integer bit
# operations, recursion and branches.
import sys


def size_for(preset):
    if preset == "small":
        return 8
    if preset == "large":
        return 14
    return 12


# columns, left and right hold the squares of this row already attacked
# along columns and the two diagonals.
def solve(n, row, columns, left, right):
    if row == n:
        return 1
    count = 0
    all_ = (1 << n) - 1
    free = ~(columns | left | right) & all_
    while free != 0:
        bit = free & -free
        free = free ^ bit
        count += solve(n, row + 1, columns | bit, ((left | bit) << 1) & all_, (right | bit) >> 1)
    return count


def main(args):
    preset = "medium"
    if len(args) > 0:
        preset = args[0]
    n = size_for(preset)
    print(solve(n, 0, 0, 0, 0))


main(sys.argv[1:])
