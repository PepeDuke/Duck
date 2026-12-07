# sieve: Sieve of Eratosthenes, counting the primes up to n. A classic of
# cross-language comparisons; one large bool array with strided writes.
import sys


def size_for(preset):
    if preset == "small":
        return 1000000
    if preset == "large":
        return 100000000
    return 10000000


def main(args):
    preset = "medium"
    if len(args) > 0:
        preset = args[0]
    n = size_for(preset)

    # composite[i] is true once i is known not to be prime.
    composite = []
    for i in range(n + 1):
        composite.append(False)

    count = 0
    for i in range(2, n + 1):
        if not composite[i]:
            count += 1
            j = i * i
            while j <= n:
                composite[j] = True
                j += i
    print(count)


main(sys.argv[1:])
