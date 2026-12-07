// binary-trees (The Computer Language Benchmarks Game): allocates and frees
// many perfect binary trees, plus one long-lived tree. Measures heap
// allocation, ownership and recursive traversal. Every node is its own
// allocation, owned by its parent.
#include <cstdio>
#include <memory>
#include <string>

struct Node
{
    std::unique_ptr<Node> Left;
    std::unique_ptr<Node> Right;

    // Number of nodes in this subtree.
    int Check()
    {
        if (Left)
            return 1 + Left->Check() + Right->Check();
        return 1;
    }
};

static int SizeFor(const std::string& preset)
{
    if (preset == "small")
        return 14;
    if (preset == "large")
        return 21;
    return 17;
}

static std::unique_ptr<Node> Bottom(int depth)
{
    std::unique_ptr<Node> node = std::make_unique<Node>();
    if (depth > 0)
    {
        node->Left = Bottom(depth - 1);
        node->Right = Bottom(depth - 1);
    }
    return node;
}

int main(int argc, char** argv)
{
    std::string preset = "medium";
    if (argc > 1)
        preset = argv[1];
    int minDepth = 4;
    int maxDepth = SizeFor(preset);
    if (maxDepth < minDepth + 2)
        maxDepth = minDepth + 2;

    {
        std::unique_ptr<Node> stretch = Bottom(maxDepth + 1);
        std::printf("%d\n", stretch->Check());
    }

    std::unique_ptr<Node> longLived = Bottom(maxDepth);

    for (int depth = minDepth; depth <= maxDepth; depth += 2)
    {
        int iterations = 1 << (maxDepth - depth + minDepth);
        int check = 0;
        for (int i = 0; i < iterations; i++)
        {
            std::unique_ptr<Node> tree = Bottom(depth);
            check += tree->Check();
        }
        std::printf("%d\n", iterations);
        std::printf("%d\n", check);
    }

    std::printf("%d\n", longLived->Check());
    return 0;
}
