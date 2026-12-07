# binary-trees (The Computer Language Benchmarks Game): allocates and frees
# many perfect binary trees, plus one long-lived tree. Measures heap
# allocation, ownership and recursive traversal. Every node is its own
# allocation, owned by its parent.
import sys


class Node:
    __slots__ = ("Left", "Right")

    def __init__(self):
        self.Left = None
        self.Right = None

    # Number of nodes in this subtree.
    def check(self):
        if self.Left is not None:
            return 1 + self.Left.check() + self.Right.check()
        return 1


def size_for(preset):
    if preset == "small":
        return 14
    if preset == "large":
        return 21
    return 17


def bottom(depth):
    node = Node()
    if depth > 0:
        node.Left = bottom(depth - 1)
        node.Right = bottom(depth - 1)
    return node


def main(args):
    preset = "medium"
    if len(args) > 0:
        preset = args[0]
    min_depth = 4
    max_depth = size_for(preset)
    if max_depth < min_depth + 2:
        max_depth = min_depth + 2

    stretch = bottom(max_depth + 1)
    print(stretch.check())
    stretch = None

    long_lived = bottom(max_depth)

    for depth in range(min_depth, max_depth + 1, 2):
        iterations = 1 << (max_depth - depth + min_depth)
        check = 0
        for i in range(iterations):
            tree = bottom(depth)
            check += tree.check()
        print(iterations)
        print(check)

    print(long_lived.check())


main(sys.argv[1:])
