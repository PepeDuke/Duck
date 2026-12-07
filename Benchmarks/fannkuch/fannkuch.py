# fannkuch-redux (The Computer Language Benchmarks Game): for every
# permutation of 1..n, count the prefix reversals ("pancake flips") needed to
# bring 1 to the front. Prints a checksum and the maximum flip count.
# Small integer arrays, data-dependent branches and loops.
import sys


def size_for(preset):
    if preset == "small":
        return 8
    if preset == "large":
        return 11
    return 10


def fannkuch(n):
    perm = []
    perm1 = []
    count = []
    for i in range(n):
        perm.append(0)
        perm1.append(i)
        count.append(0)

    max_flips = 0
    checksum = 0
    perm_count = 0
    r = n
    while True:
        while r != 1:
            count[r - 1] = r
            r -= 1

        for i in range(n):
            perm[i] = perm1[i]

        flips = 0
        k = perm[0]
        while k != 0:
            i = 0
            j = k
            while i < j:
                t = perm[i]
                perm[i] = perm[j]
                perm[j] = t
                i += 1
                j -= 1
            flips += 1
            k = perm[0]

        if flips > max_flips:
            max_flips = flips
        if perm_count % 2 == 0:
            checksum += flips
        else:
            checksum -= flips

        # Advance to the next permutation in the counting order.
        while True:
            if r == n:
                print(checksum)
                print(max_flips)
                return
            perm0 = perm1[0]
            for i in range(r):
                perm1[i] = perm1[i + 1]
            perm1[r] = perm0
            count[r] -= 1
            if count[r] > 0:
                break
            r += 1
        perm_count += 1


def main(args):
    preset = "medium"
    if len(args) > 0:
        preset = args[0]
    fannkuch(size_for(preset))


main(sys.argv[1:])
