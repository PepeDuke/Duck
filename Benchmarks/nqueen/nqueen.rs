// nqueen (attractivechaos/plb2): counts every placement of n non-attacking
// queens on an n-by-n board with a recursive bitmask search. Integer bit
// operations, recursion and branches.
fn size_for(preset: &str) -> i32 {
    if preset == "small" {
        return 8;
    }
    if preset == "large" {
        return 14;
    }
    12
}

// columns, left and right hold the squares of this row already attacked
// along columns and the two diagonals.
fn solve(n: i32, row: i32, columns: i32, left: i32, right: i32) -> i32 {
    if row == n {
        return 1;
    }
    let mut count = 0;
    let all = (1 << n) - 1;
    let mut free = !(columns | left | right) & all;
    while free != 0 {
        let bit = free & -free;
        free = free ^ bit;
        count += solve(n, row + 1, columns | bit, ((left | bit) << 1) & all, (right | bit) >> 1);
    }
    count
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    let mut preset = "medium".to_string();
    if args.len() > 0 {
        preset = args[0].clone();
    }
    let n = size_for(&preset);
    println!("{}", solve(n, 0, 0, 0, 0));
}
