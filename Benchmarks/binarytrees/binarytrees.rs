// binary-trees (The Computer Language Benchmarks Game): allocates and frees
// many perfect binary trees, plus one long-lived tree. Measures heap
// allocation, ownership and recursive traversal. Every node is its own
// allocation, owned by its parent.
struct Node {
    left: Option<Box<Node>>,
    right: Option<Box<Node>>,
}

impl Node {
    // Number of nodes in this subtree.
    fn check(&self) -> i32 {
        if let (Some(left), Some(right)) = (&self.left, &self.right) {
            return 1 + left.check() + right.check();
        }
        1
    }
}

fn size_for(preset: &str) -> i32 {
    if preset == "small" {
        return 14;
    }
    if preset == "large" {
        return 21;
    }
    17
}

fn bottom(depth: i32) -> Box<Node> {
    let mut node = Box::new(Node { left: None, right: None });
    if depth > 0 {
        node.left = Some(bottom(depth - 1));
        node.right = Some(bottom(depth - 1));
    }
    node
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let mut preset = "medium".to_string();
    if args.len() > 0 {
        preset = args[0].clone();
    }
    let min_depth = 4;
    let mut max_depth = size_for(&preset);
    if max_depth < min_depth + 2 {
        max_depth = min_depth + 2;
    }

    {
        let stretch = bottom(max_depth + 1);
        println!("{}", stretch.check());
    }

    let long_lived = bottom(max_depth);

    let mut depth = min_depth;
    while depth <= max_depth {
        let iterations = 1 << (max_depth - depth + min_depth);
        let mut check = 0;
        for _i in 0..iterations {
            let tree = bottom(depth);
            check += tree.check();
        }
        println!("{}", iterations);
        println!("{}", check);
        depth += 2;
    }

    println!("{}", long_lived.check());
}
