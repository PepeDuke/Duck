# collatz: finds the start below n with the longest Collatz sequence
# (n -> n/2 if even, 3n+1 if odd, until 1). Pure 64-bit integer arithmetic
# with unpredictable branches and no memory traffic.
import sys


def size_for(preset):
    if preset == "small":
        return 100000
    if preset == "large":
        return 3000000
    return 300000


def chain_length(start):
    value = start
    length = 1
    while value != 1:
        if value % 2 == 0:
            value = value // 2
        else:
            value = 3 * value + 1
        length += 1
    return length


def main(args):
    preset = "medium"
    if len(args) > 0:
        preset = args[0]
    n = size_for(preset)

    best_start = 1
    best_length = 1
    for start in range(1, n):
        length = chain_length(start)
        if length > best_length:
            best_length = length
            best_start = start
    print(best_start)
    print(best_length)


main(sys.argv[1:])
